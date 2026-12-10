#include "runtime.hpp"
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <sys/socket.h>
#include <cstring>
#include <set>

namespace relay {
namespace {
struct CaptureQueue {
    std::mutex m;std::condition_variable cv;std::deque<Record> q;
    size_t bytes=0,limit;bool done=false;
    explicit CaptureQueue(size_t max):limit(max){}
    bool push(Record r) {
        std::lock_guard lock(m);size_t charge=64+r.payload.size();
        if(bytes+charge>limit)return false;
        bytes+=charge;q.push_back(std::move(r));cv.notify_one();return true;
    }
    std::vector<Record> take(){
        std::unique_lock lock(m);cv.wait(lock,[&]{return done||!q.empty();});
        std::vector<Record> batch;size_t used=0;
        while(!q.empty() && batch.size()<max_count){
            auto n=q.front().payload.size();if(used+4+n>max_body)break;
            used+=4+n;bytes-=64+n;batch.push_back(std::move(q.front()));q.pop_front();
        }
        return batch;
    }
    void finish(){std::lock_guard lock(m);done=true;cv.notify_all();}
};
unsigned interface_index(int fd,asio::ip::address_v4 addr) {
    // Enumerate IPv4 assignments through the existing UDP socket.
    std::vector<ifreq> entries(16);
    for(;;){
        ifconf conf{};conf.ifc_len=static_cast<int>(entries.size()*sizeof(ifreq));
        conf.ifc_req=entries.data();
        require(ioctl(fd,SIOCGIFCONF,&conf)==0,"cannot enumerate IPv4 interfaces");
        size_t used=static_cast<size_t>(conf.ifc_len)/sizeof(ifreq);
        if(used<entries.size()){
            for(size_t i=0;i<used;++i){
                auto& req=entries[i];sockaddr_in in{};memcpy(&in,&req.ifr_addr,sizeof in);
                if(in.sin_family==AF_INET && ntohl(in.sin_addr.s_addr)==addr.to_uint()){
                    require(ioctl(fd,SIOCGIFINDEX,&req)==0,"cannot resolve ifindex");
                    return req.ifr_ifindex;
                }
            }
            throw std::runtime_error("interface IPv4 not assigned: "+addr.to_string());
        }
        entries.resize(entries.size()*2);
    }
}
class Input {
    struct Entry {uint16_t id;std::optional<uint32_t> source;};
    udp::socket socket_;CaptureQueue& q_;Metrics& m_;
    std::map<std::pair<unsigned,uint32_t>,Entry> routes_;
    std::array<uint8_t,max_udp> buffer_{};
    uint32_t previous_drops_=0;
public:
    Input(asio::io_context& io,uint16_t port,const Config& c,CaptureQueue& q,Metrics& m)
        :socket_(io,udp::v4()),q_(q),m_(m) {
        socket_.set_option(udp::socket::reuse_address(true));
        socket_.set_option(asio::socket_base::receive_buffer_size(8<<20));
        int on=1,off=0,fd=socket_.native_handle();
        require(setsockopt(fd,IPPROTO_IP,IP_PKTINFO,&on,sizeof on)==0 &&
            setsockopt(fd,IPPROTO_IP,IP_MULTICAST_ALL,&off,sizeof off)==0 &&
            setsockopt(fd,SOL_SOCKET,SO_RXQ_OVFL,&on,sizeof on)==0,"UDP metadata setup failed");
        socket_.bind({udp::v4(),port});
        for(auto& [id,r]:c.routes)if(r.in_port==port){
            auto idx=interface_index(fd,r.in_if);
            Entry e{id,std::nullopt};
            if(r.source_filter!="-")e.source=asio::ip::make_address_v4(r.source_filter).to_uint();
            routes_.emplace(std::make_pair(idx,r.in_group.to_uint()),e);
            if(e.source){
                ip_mreq_source req{};
                req.imr_multiaddr.s_addr=htonl(r.in_group.to_uint());
                req.imr_interface.s_addr=htonl(r.in_if.to_uint());req.imr_sourceaddr.s_addr=htonl(*e.source);
                require(setsockopt(fd,IPPROTO_IP,IP_ADD_SOURCE_MEMBERSHIP,&req,sizeof req)==0,"SSM join failed");
            }else socket_.set_option(asio::ip::multicast::join_group(r.in_group,r.in_if));
        }
    }
    void start(){
        socket_.async_wait(udp::socket::wait_read,[this](asio::error_code ec){
            if(ec==asio::error::operation_aborted)return;
            if(ec)fatal("UDP wait: "+ec.message());
            for(unsigned i=0;i<64 && receive();++i){}
            start();
        });
    }
private:
    bool receive(){
        alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(in_pktinfo))+CMSG_SPACE(sizeof(uint32_t))]{};
        sockaddr_in sender{};iovec iov{buffer_.data(),buffer_.size()};
        msghdr msg{};msg.msg_name=&sender;msg.msg_namelen=sizeof sender;msg.msg_iov=&iov;msg.msg_iovlen=1;
        msg.msg_control=control;msg.msg_controllen=sizeof control;
        ssize_t n=recvmsg(socket_.native_handle(),&msg,MSG_DONTWAIT);
        if(n<0){
            if(errno==EAGAIN || errno==EWOULDBLOCK)return false;
            if(errno==EINTR)return true;
            fatal(std::string("recvmsg: ")+strerror(errno));
        }
        if(msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC)){++m_.dropped;return true;}
        std::pair<unsigned,uint32_t> key{};
        for(auto* h=CMSG_FIRSTHDR(&msg);h;h=CMSG_NXTHDR(&msg,h)){
            if(h->cmsg_level==IPPROTO_IP && h->cmsg_type==IP_PKTINFO){
                in_pktinfo info{};memcpy(&info,CMSG_DATA(h),sizeof info);
                key={info.ipi_ifindex,ntohl(info.ipi_addr.s_addr)};
            }else if(h->cmsg_level==SOL_SOCKET && h->cmsg_type==SO_RXQ_OVFL){
                uint32_t v;memcpy(&v,CMSG_DATA(h),sizeof v);
                m_.kernel_drops+=uint32_t(v-previous_drops_);previous_drops_=v;
            }
        }
        auto it=routes_.find(key);if(it==routes_.end())return true;
        if(it->second.source && *it->second.source!=ntohl(sender.sin_addr.s_addr))return true;
        ++m_.captured;
        if(!q_.push({it->second.id,Bytes(buffer_.begin(),buffer_.begin()+n),wall_ns()}))++m_.dropped;
        return true;
    }
};
class Publisher {
    asio::io_context io_; Wake wake_{io_}; const Config& c_;Journal& journal_;Metrics& m_;
    struct Output {udp::socket socket;udp::endpoint dest;};
    std::map<uint16_t,Output> outputs_; std::thread thread_;
    Task loop(){
        uint64_t next=journal_.mark()+1;
        for(;;){
            auto records=journal_.read(next,max_body);
            if(records.empty()){co_await wake_.wait();continue;}
            for(auto& r:records){
                auto& out=outputs_.at(r.route);
                for(;;){
                    asio::error_code ec;
                    auto n=co_await out.socket.async_send_to(asio::buffer(r.payload),out.dest,
                        asio::redirect_error(asio::use_awaitable,ec));
                    if(!ec && n==r.payload.size())break;
                    note("UDP publish blocked at seq "+std::to_string(next)+": "+ec.message());
                    asio::steady_timer timer(io_,1s);co_await timer.async_wait(asio::use_awaitable);
                }
                ++next;++m_.published;
            }
            journal_.checkpoint(next-1);
        }
    }
public:
    Publisher(const Config& c,Journal& j,Metrics& m):c_(c),journal_(j),m_(m){
        for(auto& [id,r]:c_.routes){
            udp::socket s(io_,udp::v4());s.set_option(udp::socket::reuse_address(true));
            s.bind({r.out_if,r.source_port});
            s.set_option(asio::ip::multicast::outbound_interface(r.out_if));
            s.set_option(asio::ip::multicast::hops(r.ttl));
            outputs_.emplace(id,Output{std::move(s),{r.out_group,r.out_port}});
        }
        asio::co_spawn(io_,loop(),[](std::exception_ptr e){
            if(e)try{std::rethrow_exception(e);}catch(const std::exception& ex){fatal(ex.what());}
        });
        thread_=std::thread([this]{io_.run();});
    }
    void notify(){asio::post(io_,[this]{wake_.notify();});}
    ~Publisher(){io_.stop();thread_.join();}
};
}
void run_source(asio::io_context& net,const Config& c,Journal& journal,Metrics& m){
    asio::io_context ingress;CaptureQueue queue(c.queue_bytes);Wake wake(net);
    std::vector<std::unique_ptr<Input>> inputs;std::set<uint16_t> ports;
    for(auto& [id,r]:c.routes)if(ports.insert(r.in_port).second){
        inputs.push_back(std::make_unique<Input>(ingress,r.in_port,c,queue,m));inputs.back()->start();
    }
    std::thread disk([&]{
        try {
            uint64_t next=journal.end()+1;
            for(;;){
                auto records=queue.take();if(records.empty())break;
                journal.append(next,records);next+=records.size();
                asio::post(net,[&wake]{wake.notify();});
            }
        }catch(const std::exception& ex){fatal(ex.what());}
    });
    std::thread capture([&]{ingress.run();});
    asio::co_spawn(net,send_loop(net,c,journal,m,wake),[](std::exception_ptr e){
        if(e)try{std::rethrow_exception(e);}catch(const std::exception& ex){fatal(ex.what());}
    });
    net.run();ingress.stop();capture.join();queue.finish();disk.join();
}
void run_receiver(asio::io_context& net,const Config& c,Journal& j,Metrics& m){
    Publisher pub(c,j,m);
    asio::co_spawn(net,receive_loop(net,c,j,m,[&]{pub.notify();}),[](std::exception_ptr e){
        if(e)try{std::rethrow_exception(e);}catch(const std::exception& ex){fatal(ex.what());}
    });
    net.run();
}
}
