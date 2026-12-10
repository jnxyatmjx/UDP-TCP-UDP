#include "protocol.hpp"
#include <algorithm>
#include <limits>

namespace relay {
void require(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
uint64_t get(View b, size_t pos, size_t n) {
    require(n <= 8 && pos <= b.size() && n <= b.size()-pos, "truncated field");
    uint64_t v = 0;
    for (uint8_t x : b.subspan(pos,n)) v = (v<<8) | x;
    return v;
}
void put(Bytes& b, uint64_t v, size_t n) {
    for (size_t k=n; k>0; --k) b.push_back(static_cast<uint8_t>(v >> ((k-1)*8)));
}
uint32_t checksum(View prefix, View raw) {
    static const auto table=[] {
        std::array<uint32_t,256> t{};
        for (uint32_t i=0; i<t.size(); ++i) {
            uint32_t x=i;
            for (int bit=0; bit<8; ++bit) x=(x>>1) ^ ((0u-(x&1)) & 0x82f63b78);
            t[i]=x;
        }
        return t;
    }();
    uint32_t x=~0u;
    for (auto part : {prefix,raw}) for (uint8_t c : part) x=table[(x^c)&255]^(x>>8);
    return ~x;
}
Header parse_header(View b) {
    require(b.size()==32 && get(b,0,4)==0x4c4d4554 && b[4]==2 && b[7]==0,"bad v2 header");
    Header h{static_cast<Type>(b[5]), b[6], get(b,8,8), uint32_t(get(b,16,4)),
        uint32_t(get(b,20,4)), uint32_t(get(b,24,4)), uint32_t(get(b,28,4))};
    require(h.raw<=max_body && h.wire<=max_body,"oversize frame");
    if (h.type==data) {
        require(h.seq>0 && h.count>0 && h.count<=max_count &&
            h.seq <= UINT64_MAX-h.count && h.raw>=4*h.count,"bad DATA range");
        require((h.codec==0 && h.raw==h.wire) ||
            (h.codec==1 && h.wire>0 && h.wire<h.raw),"bad DATA codec or lengths");
    } else {
        require(h.type==hello || h.type==resume || h.type==ack,"unknown type");
        unsigned n=h.type==hello ? 25 : 0;
        require(!h.codec && !h.count && h.raw==n && h.wire==n &&
            (h.type!=hello || !h.seq),"invalid control frame");
    }
    return h;
}
Bytes pack(Type type,uint64_t seq,uint32_t count,View raw,View wire,uint8_t codec) {
    Bytes out; out.reserve(header_size+wire.size());
    put(out,0x4c4d4554,4); out.insert(out.end(),{2,uint8_t(type),codec,0});
    put(out,seq,8); put(out,count,4); put(out,raw.size(),4); put(out,wire.size(),4);
    put(out,checksum(out,raw),4);
    out.insert(out.end(),wire.begin(),wire.end()); return out;
}
Frame unpack(View header,View wire,ZSTD_DCtx* ctx) {
    Header h=parse_header(header);
    require(wire.size()==h.wire,"short frame");
    Bytes body(h.raw);
    if (h.codec) {
        require(ctx && ZSTD_findFrameCompressedSize(wire.data(),wire.size())==wire.size()
            && ZSTD_getDictID_fromFrame(wire.data(),wire.size())==0,"invalid zstd frame");
        require(wire.size()>=5 && wire[0]==0x28 && wire[1]==0xb5 && wire[2]==0x2f && wire[3]==0xfd,"bad zstd magic");
        // A single-segment frame uses its content size as its window.
        if (wire[4]&0x20) {
            require(ZSTD_getFrameContentSize(wire.data(),wire.size())==h.raw,"invalid single-segment size");
        } else {
            require(wire.size()>=6 && wire[5]<=56,"zstd window exceeds 128 KiB");
        }
        require(ZSTD_decompressDCtx(ctx,body.data(),body.size(),wire.data(),wire.size())==h.raw,"decode failed");
    } else std::copy(wire.begin(),wire.end(),body.begin());
    require(checksum(header.first(28),body)==h.crc,"CRC32C mismatch");
    return {h,std::move(body)};
}
Bytes records_body(std::span<const Record> records) {
    Bytes buf;
    for (const auto& r:records) {
        require(r.route && r.payload.size()<=max_udp,"bad input record");
        put(buf,r.route,2); put(buf,r.payload.size(),2);
        buf.insert(buf.end(),r.payload.begin(),r.payload.end());
    }
    return buf;
}
std::vector<Record> parse_records(const Frame& f) {
    View b=f.body;
    std::vector<Record> out; out.reserve(f.h.count);
    for (uint32_t i=0;i<f.h.count;++i) {
        uint16_t route=get(b,0,2); size_t len=get(b,2,2);
        require(route && len<=max_udp && len<=b.size()-4,"bad record");
        out.push_back({route,Bytes(b.begin()+4,b.begin()+4+len)});
        b=b.subspan(4+len);
    }
    require(b.empty(),"trailing data"); return out;
}
Encoder::Encoder(double bps,double dec):context_(ZSTD_createCCtx()),bps_(bps),decode_ns_byte_(dec) {
    require(context_ && bps>0,"encoder initialization failed");
}
Encoder::~Encoder(){ ZSTD_freeCCtx(context_); }
Bytes Encoder::encode(uint64_t seq,std::span<const Record> r,bool compress) {
    Bytes raw=records_body(r);
    if (compress && raw.size()>512) {
        auto& s=stats_[raw.size()<=2048?0:raw.size()<=8192?1:raw.size()<=16384?2:3];
        double benefit=8e9*raw.size()*s.saving/bps_;
        bool sample=(s.attempts++ % 128)==0;
        if (sample || benefit > 1.2*(s.cost_ns+raw.size()*decode_ns_byte_)) {
            auto start=Clock::now(); Bytes zipped(ZSTD_compressBound(raw.size()));
            size_t n=ZSTD_compressCCtx(context_,zipped.data(),zipped.size(),raw.data(),raw.size(),1);
            s.cost_ns=.8*s.cost_ns+.2*std::chrono::duration<double,std::nano>(Clock::now()-start).count();
            if (!ZSTD_isError(n)) {
                double saving=1.-double(n)/raw.size();
                s.saving=.8*s.saving+.2*saving;
                if (n<raw.size()) return pack(data,seq,r.size(),raw,View(zipped).first(n),1);
            }
        }
    }
    return pack(data,seq,r.size(),raw,raw);
}
}
