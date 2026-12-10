# UDP-TCP-UDP

Linux C++20 透明组播网关。A、B 实时流各运行一对进程并各占一条 TCP 长连接。按入接口、组地址和端口识别数据报，保留载荷和分包，支持 v2 RAW/Zstandard、CRC32C、磁盘续传和按路由重新组播。协议和开盘压测方案见 [传输设计](docs/transport.md)。

## 构建与测试

需要支持 C++20 协程的编译器、GNU Make、standalone Asio 和 libzstd 开发头文件。Python 3 用于集成测试。Debian/Ubuntu 示例：

```sh
sudo apt-get install g++ make libasio-dev libzstd-dev python3
make -j2
make test
```

也可使用 Asio 1.30.2 源码中的 `asio/include` 目录：

```sh
make ASIO_INCLUDE=/absolute/path/to/asio/include
make ASIO_INCLUDE=/absolute/path/to/asio/include test
```

测试使用 Linux 回环接口及临时目录，无需交易所连接。集成测试需要当前进程可以绑定本地 TCP 端口、加入 IPv4 组播组。测试覆盖 CRC 互通样例、最大和空数据报、同端口多个组、双线转发、磁盘尾部恢复、旧段回收、单路掉线后积压重放。性能验收请按设计文档回放同一份双路开盘 PCAP 并分别限速、测时。

## 部署

1. 复制 [A 配置](examples/a.conf)、[B 配置](examples/b.conf)，用实际地址、网卡 IPv4 和订阅组填入所有 route。示例地址只用于说明。准备持久磁盘存放 spool，生产请使用绝对路径。
2. 为每条线路生成并固定 16 字节世代标识（32 个 hex 字符），把同线路配置部署到两端。tcp 的 IPv4 应为大陆网关上可绑定、源端可达的地址。发布出口、TTL、源端口和源特定组播由 route 设置。使用 ASM 时源过滤字段填 `-`。
3. 在大陆分别启动两个 receiver，在源头分别启动两个 source。每条命令都是独立前台服务，可由现有服务管理器管控：

```sh
# 大陆，两个终端或两个服务
./build/mdrelay receiver /etc/mdrelay/a.conf
./build/mdrelay receiver /etc/mdrelay/b.conf
# 源端，两个终端或两个服务
./build/mdrelay source /etc/mdrelay/a.conf
./build/mdrelay source /etc/mdrelay/b.conf
```

route 字段依次为编号、入接口 IPv4、输入组、输入端口、出口 IPv4、输出组、输出端口、TTL、UDP 本地源端口（0 为系统分配）、可选输入源 IP。每个入接口/组/端口有且只有一个路由。Linux IP_PKTINFO 区分同一目的端口上的组和接口。大陆端使用本地地址发组播，按源地址过滤的下游要配置对应发布源。隔离两端组播网络，避免回灌。程序实现的是专线内明文 TCP，两端端口应仅向预期对端开放。

## 发送策略和调节

- 空闲时磁盘提交完成立即唤醒发送路径，小于等于 512 字节的原始块直接发 RAW。有积压时只合并已就绪记录，块目标可用 `block_bytes`（4–16 KiB）调整。合法超大单包完整成块。
- `link_bps` 是此线路在共享专线上预估可获得的有效 bit/s；`decode_ns_per_byte` 是大陆解码成本的估值。按长度分档跟踪压缩节省量和耗时，用二者判断是否尝试 Zstd level 1；无收益时发原块。可用 `compression raw` 做无压缩对照。
- `window_bytes` 限制本线路已发未确认的编码字节。若达到窗口，暂停从日志发新数据。UDP 线程继续向有界队列收包，磁盘线程独立提交。进程每五秒输出收包、丢包、连续提交及确认/发布水位、编码块和编码字节、重连等计数，以及本地最老未确认/未发布记录的年龄（oldest_pending_ms）。采集时间保存在日志的独立校验区内。用端侧抓包和时钟校准测端到端延迟。
- `retention_seconds` 按已确认（大陆端为已发布）且已关闭的日志段的最后写入时间回收，活动段始终保留。源端日志存原始数据。磁盘应至少覆盖双路同时开盘的原始吞吐、目标故障窗口和保留期。监测实际网卡丢包及磁盘余量；Linux socket 缓冲上限也会影响开盘收包。
- 同一日志目录只允许一个进程。不要在有积压时改变 epoch、map_version 或路由；网关会拒绝用不同身份打开原日志。世代切换先排空和发布旧数据，保留旧日志，使用新目录及新世代启动。

## 可靠性边界

源端完整的连续提交可以续传；大陆端先校验整个块并持久化，再发送累计 ACK，发布线程独立工作。进程退出前收到但尚未提交的包、UDP 内核或内存队列溢出、末端局域网丢包，都超出持久日志的保证范围。崩溃时，已广播但未更新发布水位的末尾批次可能重播。保持原有重复和乱序，不跨 A/B 去重。

8 MiB 分段日志顺序追加，数据和水位分别校验，重启校验已保留段并恢复索引，只截去段尾的不完整写入。日志损坏或磁盘写入失败需要关注告警，恢复前保留两端目录。两端管理脚本应监测进程退出和计数。
