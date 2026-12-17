#include "runtime.hpp"
#include <csignal>
#include <sstream>
using namespace relay;
namespace {
Task report(asio::io_context& io,Journal& j,Metrics& m){
    asio::steady_timer timer(io);
    for(;;){
        timer.expires_after(5s);co_await timer.async_wait(asio::use_awaitable);
        std::ostringstream line;
        line<<"stats captured="<<m.captured<<" queue_or_trunc_drops="<<m.dropped
            <<" socket_drops="<<m.kernel_drops<<" committed="<<j.end()<<" checkpoint="<<j.mark()
            <<" raw_blocks="<<m.raw<<" zstd_blocks="<<m.compressed<<" wire_bytes="<<m.wire_bytes
            <<" oldest_pending_ms="<<j.oldest_pending_ms()<<" published="<<m.published<<" reconnects="<<m.reconnects;
        note(line.str());
    }
}
}
int main(int argc,char** argv){
    try{
        require(argc==3,"usage: mdrelay source|receiver CONFIG");
        std::string role=argv[1];require(role=="source"||role=="receiver","invalid role");
        auto c=load_config(argv[2],role=="source");
        Journal j(c.dir,c.identity,std::chrono::seconds(c.retention));
        Metrics m;asio::io_context io;asio::signal_set stop(io,SIGINT,SIGTERM);
        stop.async_wait([&](auto,int){io.stop();});
        asio::co_spawn(io,report(io,j,m),asio::detached);
        note(role+" line="+(c.line==1?"A":"B")+" journal="+c.dir.string());
        if(role=="source")run_source(io,c,j,m);else run_receiver(io,c,j,m);
    }catch(const std::exception& ex){note(ex.what());return 1;}
}
