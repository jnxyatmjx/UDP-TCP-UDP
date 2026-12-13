"""Loopback multicast and real TCP across two isolated line processes."""
import contextlib
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

BIN = str(Path(sys.argv[1]).resolve())
LOCAL = "127.0.0.1"
IFACE = socket.inet_aton(LOCAL)


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind((LOCAL, 0))
        return sock.getsockname()[1]


def listener(group, port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    # A replay can publish the entire backlog before the test starts reading.
    # Leave room for per-datagram kernel overhead, not just payload bytes.
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.IPPROTO_IP, 49, 0)  # Linux IP_MULTICAST_ALL
    sock.bind((group, port))
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(group) + IFACE)
    sock.settimeout(8)
    return sock


def listener_stats(sock):
    effective = sock.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
    drops = "unavailable"
    inode = str(os.fstat(sock.fileno()).st_ino)
    try:
        for row in Path("/proc/net/udp").read_text().splitlines()[1:]:
            fields = row.split()
            if len(fields) >= 13 and fields[9] == inode:
                drops = fields[-1]
                break
    except OSError:
        pass
    return f"SO_RCVBUF={effective} bytes, kernel_drops={drops}"


class Line:
    def __init__(self, root, name, index, pool):
        self.procs = {}
        self.root, self.name, self.pool = root, name, pool
        self.inputs = [f"239.192.{index}.1", f"239.192.{index}.2"]
        self.outputs = [f"239.193.{index}.1", f"239.193.{index}.2"]
        self.port = free_port(socket.SOCK_DGRAM)
        output_port = free_port(socket.SOCK_DGRAM)
        self.listeners = [pool.enter_context(listener(g, output_port)) for g in self.outputs]
        self.tcp = free_port(socket.SOCK_STREAM)
        self.config = root / f"{name}.conf"
        routes = [f"route {n} {LOCAL} {a} {self.port} {LOCAL} {b} {output_port} 1 0 -"
                  for n, (a, b) in enumerate(zip(self.inputs, self.outputs), 1)]
        self.config.write_text("\n".join([f"line {name}", f"epoch {'ab'*16}", "map_version 1",
                                         f"tcp {LOCAL} {self.tcp}", f"spool {root}", *routes]))

    def start(self, role):
        log = self.pool.enter_context((self.root / f"{self.name}-{role}.log").open("ab", buffering=0))
        proc = subprocess.Popen([BIN, role, str(self.config)], stdout=log, stderr=log)
        self.procs[role] = proc
        self.pool.callback(self.terminate, proc)

    @staticmethod
    def terminate(proc):
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=8)

    def stop(self, role, kill=False):
        p = self.procs[role]
        p.send_signal(signal.SIGKILL if kill else signal.SIGTERM)
        p.wait(timeout=8)

    def wait_resume(self, count=1):
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            logs = (self.root / f"{self.name}-source.log").read_text()
            if logs.count("TCP resumed after ") >= count:
                return
            assert self.procs["source"].poll() is None, logs
            time.sleep(.03)
        raise RuntimeError(f"{self.name} did not resume: {logs}")


def crc32c(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    return crc ^ 0xffffffff


def frame(kind, seq, count, body):
    prefix = struct.pack("!4sBBBBQIII", b"LMET", 2, kind, 0, 0, seq, count, len(body), len(body))
    return prefix + struct.pack("!I", crc32c(prefix + body)) + body


def recv_control(sock, kind, seq):
    expected = frame(kind, seq, 0, b"")
    got = bytearray()
    while len(got) < len(expected):
        chunk = sock.recv(len(expected) - len(got))
        assert chunk, "early EOF"
        got.extend(chunk)
    assert got == expected


def receiver_protocol(root, pool):
    line = Line(root, "A", 58, pool)
    line.start("receiver")

    def connect(watermark):
        deadline = time.monotonic() + 5
        while True:
            try:
                conn = socket.create_connection((LOCAL, line.tcp), timeout=3)
                break
            except ConnectionRefusedError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(.02)
        greeting = frame(1, 0, 0, b"\x01" + bytes.fromhex("ab" * 16) + struct.pack("!Q", 1))
        conn.sendall(greeting[:7])
        conn.sendall(greeting[7:])
        recv_control(conn, 2, watermark)
        return conn

    def datum(first, payloads):
        return frame(3, first, len(payloads), b"".join(struct.pack("!HH", 1, len(p)) + p for p in payloads))

    with connect(0) as c:
        c.sendall(datum(1, [b"one", b"two"])[:-1])
    with connect(0) as c:
        bad = bytearray(datum(1, [b"bad"]))
        bad[-1] ^= 1
        c.sendall(bad)
        assert c.recv(1) == b""
    with connect(0) as c:
        c.sendall(datum(1, [b"one", b"two"]) + datum(1, [b"one", b"two"]))
        recv_control(c, 4, 2)
        recv_control(c, 4, 2)
        c.sendall(datum(2, [b"two", b"three"]))
        recv_control(c, 4, 3)
        c.sendall(datum(5, [b"gap"]))
        assert c.recv(1) == b""
    with connect(3):
        pass
    for expected in (b"one", b"two", b"three"):
        assert line.listeners[0].recv(128) == expected
    line.listeners[0].settimeout(.1)
    try:
        line.listeners[0].recv(128)
    except TimeoutError:
        pass
    else:
        raise AssertionError("extra multicast datagram")
    print("fragmentation, corrupt frame, gap rejection, duplicate and overlapping replay passed")


def run(root, pool):
    sender = pool.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
    sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, IFACE)
    a = Line(root, "A", 51, pool)
    b = Line(root, "B", 52, pool)
    for line in (a, b):
        line.start("receiver")
        line.start("source")
        line.wait_resume()

    def send(line, index, payload):
        sender.sendto(payload, (line.inputs[index], line.port))

    def expect(line, index, payload, context=""):
        sock = line.listeners[index]
        try:
            received = sock.recvfrom(65536)[0]
            assert received == payload, "unexpected datagram payload or order"
        except (TimeoutError, AssertionError) as error:
            raise AssertionError(
                f"{line.name} {line.outputs[index]}:{sock.getsockname()[1]}{context}: "
                f"{type(error).__name__}: {error} ({listener_stats(sock)})"
            ) from error

    for line in (a, b):
        for i, payload in enumerate([b"", b"same", b"same", b"z"*65507, os.urandom(256)]):
            send(line, i % 2, payload)
            expect(line, i % 2, payload)

    # A's TCP link disappears. B must still deliver while A captures to disk.
    deadline = time.monotonic() + 4
    watermark = root / "receiver" / "A" / "watermark"
    while not watermark.exists() or int.from_bytes(watermark.read_bytes()[:8], "big") != 5:
        assert time.monotonic() < deadline
        time.sleep(.005)
    a.stop("receiver", kill=True)
    for i in range(120):
        send(a, 1, struct.pack("!I", i) + b"X"*800)
    send(b, 0, b"B independent")
    expect(b, 0, b"B independent")
    a.stop("source")  # drains the capture queue before exit
    a.start("source")
    a.start("receiver")
    a.wait_resume(2)
    # UDP publication may replay the last committed batch after a SIGKILL.
    for i in range(120):
        expect(a, 1, struct.pack("!I", i) + b"X"*800, context=f" replay {i + 1}/120")
    print("A/B multicast roundtrip, shared port, empty/maximum datagrams, outage and replay passed")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        try:
            with contextlib.ExitStack() as pool:
                run(root, pool)
                separate = root / "protocol"
                separate.mkdir()
                receiver_protocol(separate, pool)
        except BaseException:
            for log in root.glob("*.log"):
                print(log.name, log.read_text()[-4000:], file=sys.stderr)
            raise
