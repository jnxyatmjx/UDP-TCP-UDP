#include "config.hpp"
#include <charconv>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
namespace relay {
namespace {
uint64_t number(const std::string& s,uint64_t hi,uint64_t lo=0,int base=10){
    uint64_t n=0;auto [p,e]=std::from_chars(s.data(),s.data()+s.size(),n,base);
    require(e==std::errc{} && p==s.data()+s.size() && n>=lo && n<=hi,"invalid number "+s);return n;
}
}
Bytes Config::greeting()const{Bytes b{line};b.insert(b.end(),epoch.begin(),epoch.end());put(b,map_version,8);return b;}
Config load_config(const std::filesystem::path& path,bool source){
    Config c;std::ifstream f(path);require(f.good(),"cannot open configuration");
    std::string line,map_identity;std::set<std::string> keys,inputs;
    while(std::getline(f,line)){
        line=line.substr(0,line.find('#'));std::istringstream row(line);std::vector<std::string> w;
        for(std::string v;row>>v;)w.push_back(v);
        if(w.empty())continue;
        auto k=w[0];
        if(k=="route"){
            require(w.size()==11,"route: id in_if in_group in_port out_if out_group out_port ttl source_port source_filter");
            auto addr=asio::ip::make_address_v4(w[2]);
            Route r{uint16_t(number(w[1],65535,1)),addr,asio::ip::make_address_v4(w[3]),
                asio::ip::make_address_v4(w[5]),asio::ip::make_address_v4(w[6]),uint16_t(number(w[4],65535,1)),
                uint16_t(number(w[7],65535,1)),uint16_t(number(w[9],65535)),unsigned(number(w[8],255)),w[10]};
            require(r.in_group.is_multicast() && r.out_group.is_multicast(),"route group must be multicast");
            require(!c.routes.contains(r.id),"duplicate route id");
            require(inputs.insert(w[2]+"/"+w[3]+"/"+w[4]).second,"duplicate input endpoint");
            if(r.source_filter!="-")asio::ip::make_address_v4(r.source_filter);
            c.routes.emplace(r.id,r);
            for(auto& v:w)map_identity+=v+" ";
            map_identity+="\n"; continue;
        }
        require(keys.insert(k).second,"duplicate config key "+k);
        require(w.size()==(k=="tcp"?3u:2u),"bad config field: "+k);
        const auto& v=w[1];
        if(k=="line"){require(v=="A"||v=="B","expected A or B");c.line=v=="A"?1:2;}
        else if(k=="epoch"){
            require(v.size()==32,"epoch must contain 32 hex digits");
            for(size_t i=0;i<32;i+=2)c.epoch.push_back(number(v.substr(i,2),255,0,16));
        }else if(k=="map_version")c.map_version=number(v,UINT64_MAX,1);
        else if(k=="tcp")c.endpoint={asio::ip::make_address_v4(v),uint16_t(number(w[2],65535,1))};
        else if(k=="spool")c.dir=v;
        else if(k=="queue_bytes")c.queue_bytes=number(v,1ull<<34,131072);
        else if(k=="window_bytes")c.window=number(v,1ull<<32,max_body+header_size);
        else if(k=="block_bytes")c.target=number(v,16384,4096);
        else if(k=="retention_seconds")c.retention=number(v,365u*86400);
        else if(k=="link_bps")c.bps=number(v,100000000000ull,1);
        else if(k=="decode_ns_per_byte")c.decode_ns_byte=number(v,10000);
        else if(k=="compression"){require(v=="adaptive"||v=="raw","bad compression");c.compress=v=="adaptive";}
        else throw std::runtime_error("unknown key "+k);
    }
    require(c.line && c.epoch.size()==16 && c.map_version && c.endpoint.port() && !c.dir.empty() && !c.routes.empty(),"incomplete config");
    c.dir/=source?"source":"receiver";c.dir/=c.line==1?"A":"B";
    auto greet=c.greeting();c.identity=source?"source\n":"receiver\n";c.identity.append(greet.begin(),greet.end());
    c.identity+=map_identity;return c;
}
}
