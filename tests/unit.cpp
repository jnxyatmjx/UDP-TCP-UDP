#include "journal.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>
using namespace relay;
int main(){
    Bytes raw{0,1,0,2,0xaa,0xbb,0,2,0,0};
    auto packet=pack(data,41,2,raw,raw);
    assert(packet.size()==42 && get(packet,28,4)==0x2d817734);
    auto f=unpack(View(packet).first(32),View(packet).subspan(32),nullptr);
    auto records=parse_records(f);assert(records[1].payload.empty() && records[0].route==1);
    packet.back()^=1;
    try{unpack(View(packet).first(32),View(packet).subspan(32),nullptr);return 1;}catch(std::runtime_error&){}
    std::vector<Record> repeated{{3,Bytes(max_udp,42)}};
    Encoder encoder(5000000,3);auto z=encoder.encode(1,repeated,true);
    assert(z[6]==1);auto* dc=ZSTD_createDCtx();
    auto unpacked=unpack(View(z).first(32),View(z).subspan(32),dc);
    assert(parse_records(unpacked)[0].payload==repeated[0].payload);ZSTD_freeDCtx(dc);
    auto dir=std::filesystem::current_path()/"build"/("test-journal-"+std::to_string(getpid()));
    {
        Journal j(dir,"unit",std::chrono::seconds(0));
        j.append(1,records);j.checkpoint(1);j.resume_from(0);assert(j.mark()==0);j.checkpoint(1);
        assert(j.read(2,1)[0].route==2);
        for(int i=0;i<132;i++)j.append(j.end()+1,repeated);
        j.checkpoint(j.end());assert(j.first()>1);
    }
    std::filesystem::path newest;
    for(auto& e:std::filesystem::directory_iterator(dir))if(e.path().extension()==".seg")newest=e.path();
    {std::ofstream tail(newest,std::ios::binary|std::ios::app);tail<<"LME";}
    {Journal j(dir,"unit",std::chrono::seconds(0));assert(j.end()==134 && j.mark()==134);}
    try{Journal j(dir,"wrong epoch",std::chrono::seconds(0));return 2;}catch(std::runtime_error&){}
    std::filesystem::remove_all(dir);std::cout<<"protocol, CRC, zstd, journal restart and retention passed\n";
}
