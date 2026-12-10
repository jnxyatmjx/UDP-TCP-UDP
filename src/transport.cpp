#include "runtime.hpp"
#include <netinet/tcp.h>
#include <random>

namespace relay {
namespace {
struct Link {
    tcp::socket socket;
    std::unique_ptr<ZSTD_DCtx,decltype(&ZSTD_freeDCtx)> decoder{ZSTD_createDCtx(),ZSTD_freeDCtx};
    explicit Link(asio::io_context& io):socket(io){require(bool(decoder),"decoder allocation");}
    void tune() {
        socket.set_option(tcp::no_delay(true));
        socket.set_option(asio::socket_base::keep_alive(true));
        int idle=15, interval=5, probes=3, timeout=30000;
        for(auto [key,p]:{std::pair{TCP_KEEPIDLE,&idle},{TCP_KEEPINTVL,&interval},{TCP_KEEPCNT,&probes},{TCP_USER_TIMEOUT,&timeout}})
            require(setsockopt(socket.native_handle(),IPPROTO_TCP,key,p,sizeof(int))==0,"TCP liveness setup");
    }
    void close(){asio::error_code ignored;socket.close(ignored);}
    asio::awaitable<Frame> read(){
        std::array<uint8_t,header_size> buf{};
        co_await asio::async_read(socket,asio::buffer(buf),asio::use_awaitable);
        Header h=parse_header(buf);Bytes body(h.wire);
        if(h.wire)co_await asio::async_read(socket,asio::buffer(body),asio::use_awaitable);
        co_return unpack(buf,body,decoder.get());
    }
    Task write(Bytes packet){co_await asio::async_write(socket,asio::buffer(packet),asio::use_awaitable);}
};
Bytes control(Type type,uint64_t seq){return pack(type,seq,0,{},{});}
struct Sending {
    struct Flight{uint64_t last;size_t bytes;};
    std::deque<Flight> outstanding;
    size_t bytes=0;uint64_t sent=0,confirmed=0;bool dead=false;
};
Task read_acks(std::shared_ptr<Link> link,std::shared_ptr<Sending> s,Journal& j,Wake& wake){
    try{
        while(!s->dead){
            auto f=co_await link->read();if(s->dead)co_return;
            require(f.h.type==ack && f.h.seq>=s->confirmed && f.h.seq<=s->sent,"ACK outside sent range");
            if(f.h.seq!=s->confirmed){
                // The receiver can only commit whole newly transmitted blocks.
                auto it=std::find_if(s->outstanding.begin(),s->outstanding.end(),[&](auto& v){return v.last==f.h.seq;});
                require(it!=s->outstanding.end(),"ACK is not a block boundary");
                while(!s->outstanding.empty() && s->outstanding.front().last<=f.h.seq){
                    s->bytes-=s->outstanding.front().bytes;s->outstanding.pop_front();
                }
                s->confirmed=f.h.seq;
                if(f.h.seq>j.mark())j.checkpoint(f.h.seq);
                wake.notify();
            }
        }
    }catch(const std::exception& ex){if(!s->dead)note(std::string("ACK channel: ")+ex.what());}
    s->dead=true;link->close();wake.notify();
}
}
Task send_loop(asio::io_context& io,const Config& c,Journal& j,Metrics& m,Wake& wake){
    Encoder encoder(c.bps,c.decode_ns_byte);unsigned delay=100;std::mt19937 rng(std::random_device{}());
    for(;;){
        auto link=std::make_shared<Link>(io);auto s=std::make_shared<Sending>();
        try{
            co_await link->socket.async_connect(c.endpoint,asio::use_awaitable);link->tune();
            auto id=c.greeting();co_await link->write(pack(hello,0,0,id,id));
            auto handshake=co_await link->read();
            require(handshake.h.type==resume && handshake.h.seq<=j.end() &&
                handshake.h.seq>=j.first()-1,"invalid/unavailable resume point");
            s->confirmed=s->sent=handshake.h.seq;
            j.resume_from(s->confirmed);
            delay=100;note("TCP resumed after "+std::to_string(s->confirmed));
            asio::co_spawn(io,read_acks(link,s,j,wake),asio::detached);
            while(!s->dead){
                uint64_t next=s->sent+1;auto end=j.end();
                if(next>end || s->bytes>=c.window){co_await wake.wait();continue;}
                auto records=j.read(next,end-next<4?4096:c.target);
                require(!records.empty(),"read gap in source log");
                auto packet=encoder.encode(next,records,c.compress);
                while(!s->dead && s->bytes+packet.size()>c.window)co_await wake.wait();
                if(s->dead)break;
                s->sent=next+records.size()-1;
                s->bytes+=packet.size();s->outstanding.push_back({s->sent,packet.size()});
                if(packet[6])++m.compressed;else ++m.raw;
                m.wire_bytes+=packet.size();
                co_await link->write(std::move(packet));
            }
        }catch(const std::exception& ex){note(std::string("sender session: ")+ex.what());}
        s->dead=true;link->close();++m.reconnects;
        asio::steady_timer retry(io,std::chrono::milliseconds(delay+std::uniform_int_distribution<unsigned>(0,delay/4)(rng)));
        co_await retry.async_wait(asio::use_awaitable);delay=std::min(delay*2,5000u);
    }
}
Task receive_loop(asio::io_context& io,const Config& c,Journal& j,Metrics& m,std::function<void()> ready){
    tcp::acceptor accept(io);accept.open(tcp::v4());accept.set_option(tcp::acceptor::reuse_address(true));
    accept.bind(c.endpoint);accept.listen();
    for(;;){
        Link link(io);co_await accept.async_accept(link.socket,asio::use_awaitable);
        try{
            link.tune();auto greeting=co_await link.read();
            require(greeting.h.type==hello && greeting.body==c.greeting(),"line/epoch/map handshake mismatch");
            co_await link.write(control(resume,j.end()));
            for(;;){
                auto f=co_await link.read();require(f.h.type==data,"expected DATA");
                auto records=parse_records(f);
                for(auto& r:records)require(c.routes.contains(r.route),"unknown route");
                auto expected=j.end()+1;require(f.h.seq<=expected,"gap in incoming stream");
                if(expected-f.h.seq<records.size()){
                    auto suffix=std::span<const Record>(records).subspan(expected-f.h.seq);
                    try{j.append(expected,suffix);}catch(const std::exception& ex){fatal(ex.what());}
                    ready();
                }
                if(f.h.codec)++m.compressed;else ++m.raw;
                m.wire_bytes+=header_size+f.h.wire;
                co_await link.write(control(ack,j.end()));
            }
        }catch(const std::exception& ex){note(std::string("receiver session: ")+ex.what());}
        ++m.reconnects;
    }
}
}
