#include "journal.hpp"
#include <algorithm>
#include <charconv>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace fs=std::filesystem;
namespace relay {
namespace {
void sys(bool ok,const char* what){ if (!ok) throw std::system_error(errno,std::generic_category(),what); }
void write_all(int fd,View b) {
    while(!b.empty()){
        ssize_t n=::write(fd,b.data(),b.size());
        if(n<0 && errno==EINTR) continue;
        sys(n>0,"journal write"); b=b.subspan(n);
    }
}
Bytes read_at(int fd,size_t n,uint64_t pos) {
    Bytes b(n); size_t done=0;
    while(done<n) {
        ssize_t got=pread(fd,b.data()+done,n-done,pos+done);
        if(got<0 && errno==EINTR) continue;
        sys(got>=0,"journal read"); require(got!=0,"unexpected journal EOF"); done+=got;
    }
    return b;
}
Bytes load_file(const fs::path& p) {
    Fd fd(open(p.c_str(),O_RDONLY)); return read_at(fd.fd,fs::file_size(p),0);
}
}
Fd::Fd(int v):fd(v){sys(v>=0,"open");}
Fd::~Fd(){if(fd>=0) close(fd);}
Fd::Fd(Fd&& o) noexcept:fd(std::exchange(o.fd,-1)){}
Fd& Fd::operator=(Fd&& o) noexcept {
    if(this!=&o){if(fd>=0)close(fd);fd=std::exchange(o.fd,-1);} return *this;
}
void Journal::sync_directory(){Fd d(open(dir_.c_str(),O_DIRECTORY|O_RDONLY));sys(fsync(d.fd)==0,"directory fsync");}
void Journal::atomic_save(const char* name,View b) {
    auto temp=dir_/"state.tmp"; Fd f(open(temp.c_str(),O_WRONLY|O_CREAT|O_TRUNC,0600));
    write_all(f.fd,b); sys(fdatasync(f.fd)==0,"state sync");
    fs::rename(temp,dir_/name); sync_directory();
}
Journal::Journal(fs::path dir,const std::string& identity,std::chrono::seconds retention)
    :dir_(std::move(dir)),retention_(retention) {
    fs::create_directories(dir_);lock_=Fd(open((dir_/"lock").c_str(),O_RDWR|O_CREAT,0600));
    sys(flock(lock_.fd,LOCK_EX|LOCK_NB)==0,"journal already open");
    Bytes id{'J','N','L',1}; id.insert(id.end(),identity.begin(),identity.end());
    if(fs::exists(dir_/"identity")) require(load_file(dir_/"identity")==id,"journal configuration/epoch mismatch");
    else {
        for(auto& item:fs::directory_iterator(dir_)) require(item.path().filename()=="lock" ||
            item.path().filename()=="state.tmp","missing journal identity");
        atomic_save("identity",id);
    }
    if(fs::exists(dir_/"watermark")){
        auto b=load_file(dir_/"watermark");require(b.size()==12 && checksum({},View(b).first(8))==get(b,8,4),"bad watermark");
        mark_=get(b,0,8);
    }
    for(auto& entry:fs::directory_iterator(dir_)){
        if(entry.path().extension()!=".seg") continue;
        auto stem=entry.path().stem().string();uint64_t n=0;
        auto [ptr,ec]=std::from_chars(stem.data(),stem.data()+stem.size(),n);
        require(ec==std::errc{} && ptr==stem.data()+stem.size() && n && !segments_.contains(n),"bad segment name");
        segments_[n]=entry.path();
    }
    if(!segments_.empty()){
        end_=segments_.begin()->first-1;
        require(end_<=mark_,"missing uncheckpointed segment");
        for(auto& [n,path]:segments_)scan(n,n==segments_.rbegin()->first);
        auto path=segments_.rbegin()->second;
        writer_=Fd(open(path.c_str(),O_WRONLY|O_APPEND));size_=fs::file_size(path);
    }
    require(mark_<=end_,"watermark exceeds journal");
}
void Journal::scan(uint64_t first,bool last) {
    require(first==end_+1,"gap between segments");
    auto p=segments_.at(first);Fd f(open(p.c_str(),O_RDWR));
    uint64_t len=fs::file_size(p), off=0;
    while(off<len){
        if(len-off<header_size)break;
        auto hdr=read_at(f.fd,header_size,off);auto h=parse_header(hdr);
        require(h.type==data && !h.codec && h.seq==end_+1,"corrupt journal ordering");
        const size_t meta_size=8u*h.count+4u;
        const size_t frame_size=header_size+h.wire+meta_size;
        if(len-off<frame_size)break;
        auto frame=unpack(hdr,read_at(f.fd,h.wire,off+header_size),nullptr);
        parse_records(frame);
        auto meta=read_at(f.fd,meta_size,off+header_size+h.wire);
        require(checksum({},View(meta).first(meta_size-4))==get(meta,meta_size-4,4),"journal timestamp checksum");
        index_[h.seq]={first,off,h.count,uint32_t(frame_size)};
        end_+=h.count;off+=frame_size;
    }
    if(off<len){require(last,"incomplete closed segment");sys(ftruncate(f.fd,off)==0 && fdatasync(f.fd)==0,"repair tail");}
}
void Journal::open_segment(uint64_t first) {
    auto path=dir_/(std::to_string(first)+".seg");
    writer_=Fd(open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_APPEND,0600));
    segments_[first]=path;size_=0;sync_directory();
}
uint64_t Journal::end() const{std::lock_guard g(mutex_);return end_;}
uint64_t Journal::mark() const{std::lock_guard g(mutex_);return mark_;}
uint64_t Journal::first() const{std::lock_guard g(mutex_);return index_.empty()?end_+1:index_.begin()->first;}
void Journal::append(uint64_t first,std::span<const Record> records) {
    if(records.empty())return;
    auto body=records_body(records);require(records.size()<=max_count && body.size()<=max_body,"journal batch overflow");
    auto frame=pack(data,first,records.size(),body,body);
    size_t meta_start=frame.size();
    auto now=wall_ns();
    for(auto& item:records)put(frame,item.received_ns?item.received_ns:now,8);
    put(frame,checksum({},View(frame).subspan(meta_start)),4);
    std::lock_guard g(mutex_);
    require(first==end_+1 && first<=UINT64_MAX-records.size(),"journal append sequence");
    if(writer_.fd<0 || size_>=8*1024*1024)open_segment(first);
    write_all(writer_.fd,frame);sys(fdatasync(writer_.fd)==0,"journal data sync");
    index_[first]={segments_.rbegin()->first,size_,uint32_t(records.size()),uint32_t(frame.size())};
    end_+=records.size();size_+=frame.size();
}
void Journal::collect() {
    if(segments_.size()<2 || Clock::now()-last_gc_<std::chrono::seconds(1))return;
    last_gc_=Clock::now();
    while(segments_.size()>1){
        auto it=segments_.begin();auto next=std::next(it);
        if(next->first-1>mark_ || fs::file_time_type::clock::now()-fs::last_write_time(it->second)<retention_)break;
        fs::remove(it->second);sync_directory();index_.erase(index_.begin(),index_.lower_bound(next->first));
        segments_.erase(it);
    }
}
void Journal::save_mark(uint64_t v) {
    if(v!=mark_){Bytes b;put(b,v,8);put(b,checksum({},b),4);atomic_save("watermark",b);mark_=v;}
    collect();
}
void Journal::checkpoint(uint64_t v) {
    std::lock_guard g(mutex_);require(v>=mark_ && v<=end_,"invalid journal checkpoint");save_mark(v);
}
void Journal::resume_from(uint64_t v) {
    std::lock_guard g(mutex_);
    uint64_t floor=index_.empty()?end_:index_.begin()->first-1;
    require(v>=floor && v<=end_,"requested records unavailable");
    save_mark(v);
}
uint64_t Journal::oldest_pending_ms() const {
    std::lock_guard g(mutex_);
    if(end_==mark_)return 0;
    uint64_t seq=mark_+1;auto it=index_.upper_bound(seq);
    require(it!=index_.begin(),"missing pending batch");--it;
    const auto& b=it->second;Fd fd(open(segments_.at(b.segment).c_str(),O_RDONLY));
    uint64_t at=b.offset+b.length-4-8ull*b.count+8*(seq-it->first);
    uint64_t then=get(read_at(fd.fd,8,at),0,8),now=wall_ns();
    return now>then?(now-then)/1000000:0;
}
std::vector<Record> Journal::read(uint64_t first,size_t target) const {
    std::lock_guard g(mutex_);
    std::vector<Record> out;size_t used=0;
    if(first>end_)return out;
    auto it=index_.upper_bound(first);require(it!=index_.begin(),"requested records expired");--it;
    for(;it!=index_.end();++it){
        const auto& b=it->second;Fd fd(open(segments_.at(b.segment).c_str(),O_RDONLY));
        auto bytes=read_at(fd.fd,b.length,b.offset);
        auto h=parse_header(View(bytes).first(header_size));
        require(h.count==b.count && bytes.size()==header_size+h.wire+8u*h.count+4,"invalid stored batch length");
        auto records=parse_records(unpack(View(bytes).first(header_size),View(bytes).subspan(header_size,h.wire),nullptr));
        View meta=View(bytes).subspan(header_size+h.wire);
        require(checksum({},meta.first(meta.size()-4))==get(meta,meta.size()-4,4),"journal timestamp checksum");
        for(size_t i=0;i<records.size();++i)records[i].received_ns=get(meta,8*i,8);
        for(size_t i=first>it->first?first-it->first:0;i<records.size();++i){
            size_t n=4+records[i].payload.size();
            if(!out.empty() && used+n>target)return out;
            used+=n;out.push_back(std::move(records[i]));
            if(used>=target || out.size()>=max_count)return out;
        }
    }
    return out;
}
}
