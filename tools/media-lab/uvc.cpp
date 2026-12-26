// SPDX-License-Identifier: GPL-2.0
// Offline only. Replay the VS interface's setup/data packets without an fd.
#include <linux/videodev2.h>
#include <linux/usb/video.h>
#include <linux/usb/g_uvc.h>
#include <endian.h>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {
constexpr unsigned packet=1024, header=12, interval=666667; // 100 ns units
struct Mode {
    unsigned w,h;
    unsigned bytes() const { return w*h*2; }
    bool fits(unsigned period=interval) const {
        // Whole service opportunities in one frame. No high-bandwidth multiplier.
        return w && h && !(w%2) && w<=4096 && h<=4096 &&
               bytes()<=uint64_t(period/1250)*(packet-header);
    }
};
constexpr Mode modes[]={{320,240},{640,360}};
using Control=uvc_streaming_control;
static_assert(sizeof(Control)==34 && sizeof(usb_ctrlrequest)==8);
constexpr int probe=UVC_VS_PROBE_CONTROL, commit=UVC_VS_COMMIT_CONTROL;

Control control(unsigned index) {
    Control c{};
    c.bmHint=htole16(1);
    c.bFormatIndex=1; // YUYV, no NV12 pass-through
    c.bFrameIndex=index;
    c.dwFrameInterval=htole32(interval);
    c.dwMaxVideoFrameSize=htole32(modes[index-1].bytes());
    c.dwMaxPayloadTransferSize=htole32(packet);
    c.dwClockFrequency=htole32(48000000);
    c.bmFramingInfo=3;
    c.bPreferedVersion=c.bMinVersion=c.bMaxVersion=1;
    return c;
}

struct Slot {
    uint64_t token=0;
    std::vector<uint8_t> copy;
};
class Stream {
    unsigned iface;
    int bytes;
    int pending=0;
    unsigned proposed=0,selected=0;
    bool online=false,running=false;
    uint64_t next=1;
    Slot slots[3];

    bool setup(const usb_ctrlrequest &q, uvc_request_data &response) {
        pending=0; // a new setup supersedes any uncompleted OUT request
        unsigned selector=le16toh(q.wValue)>>8;
        unsigned len=le16toh(q.wLength);
        if (!online || le16toh(q.wIndex)!=iface || (le16toh(q.wValue)&255) ||
            (selector!=probe && selector!=commit)) return false;
        if (q.bRequest==UVC_SET_CUR) {
            if (running || held() || len!=unsigned(bytes) || q.bRequestType!=0x21) return false;
            pending=selector;
            selected=0;
            if (selector==probe) proposed=0;
            response.length=bytes;
            return true;
        }
        if (q.bRequestType!=0xa1) return false;
        unsigned index=1;
        switch (q.bRequest) {
        case UVC_GET_LEN:
            if (len!=2) return false;
            response.length=2;
            response.data[0]=bytes;
            return true;
        case UVC_GET_INFO:
            if (len!=1) return false;
            response.length=1;
            response.data[0]=3;
            return true;
        case UVC_GET_CUR:
            index=selector==probe ? proposed : selected;
            if (!index) index=1;
            break;
        case UVC_GET_MIN:
        case UVC_GET_DEF: break;
        case UVC_GET_MAX: index=2; break;
        case UVC_GET_RES: index=0; break;
        default: return false;
        }
        if (len!=unsigned(bytes)) return false;
        response.length=bytes;
        if (index) {
            auto c=control(index);
            memcpy(response.data,&c,bytes);
        }
        return true;
    }
    bool data(const uvc_request_data &d) {
        int selector=pending;
        pending=0;
        if (!online || running || !selector || d.length!=bytes) return false;
        Control c{};
        memcpy(&c,d.data,bytes);
        unsigned i=c.bFrameIndex;
        if (c.bFormatIndex!=1 || i<1 || i>2 || !modes[i-1].fits() ||
            le32toh(c.dwFrameInterval)!=interval ||
            (c.dwMaxVideoFrameSize && le32toh(c.dwMaxVideoFrameSize)!=modes[i-1].bytes()) ||
            (c.dwMaxPayloadTransferSize && le32toh(c.dwMaxPayloadTransferSize)!=packet))
            return false;
        if (selector==probe) proposed=i;
        else {
            if (i!=proposed || !c.dwMaxVideoFrameSize || !c.dwMaxPayloadTransferSize)
                return false;
            selected=i;
        }
        return true;
    }
public:
    Stream(unsigned i,int n):iface(i),bytes(n){}
    bool idle() const { return !pending && !running && !held(); }
    int held() const {
        int n=0;
        for (auto &s:slots) n+=s.token!=0;
        return n;
    }
    bool event(unsigned type,const uvc_event &e,uvc_request_data &reply) {
        reply={};
        switch (type) {
        case UVC_EVENT_CONNECT:
        case UVC_EVENT_DISCONNECT:
            pending=proposed=selected=0;
            running=online=false;
            if (type==UVC_EVENT_DISCONNECT) return true;
            online=!held() && e.speed==USB_SPEED_HIGH;
            return online;
        case UVC_EVENT_SETUP:
            if (setup(e.req,reply)) return true;
            reply.length=-EL2HLT;
            return false;
        case UVC_EVENT_DATA: return data(e.data);
        case UVC_EVENT_STREAMON:
            if (!online || !selected || pending || running || held()) return false;
            running=true;
            return true;
        case UVC_EVENT_STREAMOFF:
            pending=0;
            running=false;
            return online;
        default: return false;
        }
    }
    uint64_t produce() {
        if (!running || !next) return 0;
        for (auto &s:slots) {
            if (s.token) continue;
            s.token=next++;
            Mode mode=modes[selected-1];
            s.copy.resize(mode.bytes());
            for (unsigned y=0; y<mode.h; ++y)
                for (unsigned x=0; x<mode.w; x+=2) {
                    auto *p=&s.copy[(y*mode.w+x)*2];
                    p[0]=p[2]=16+(x+s.token)%220;
                    p[1]=p[3]=128;
                }
            return s.token;
        }
        return 0; // USB slow: no wait, never overwrite an outstanding copy
    }
    const std::vector<uint8_t> *payload(uint64_t id) const {
        for (auto &s:slots) if (id && s.token==id) return &s.copy;
        return nullptr;
    }
    bool release(uint64_t id,bool cancelled) {
        if (!id || (cancelled && running)) return false;
        for (auto &s:slots)
            if (s.token==id) { s.token=0; return true; }
        return false;
    }
};

bool number(const std::string &s,uint64_t &n) {
    std::istringstream in(s);
    return s.find_first_not_of("0123456789")==std::string::npos && (in>>n) && in.eof();
}

bool replay(std::istream &in,Stream &stream) {
    bool seen=false;
    std::string line;
    while (std::getline(in,line)) {
        std::istringstream input(line);
        std::string cmd,arg,extra;
        if (!(input>>cmd) || cmd[0]=='#') continue;
        seen=true;
        input>>arg;
        if (input>>extra) return false;
        uvc_event e{};
        uvc_request_data reply{};
        unsigned type;
        uint64_t id;
        if (cmd=="frame" && arg.empty()) {
            id=stream.produce();
            if (!id) return false;
            std::cout<<"token="<<id<<" bytes="<<stream.payload(id)->size()<<'\n';
            continue;
        }
        if (cmd=="dq" || cmd=="cancel") {
            if (!number(arg,id) || !stream.release(id,cmd=="cancel")) return false;
            continue;
        }
        if (cmd=="setup" || cmd=="data") {
            bool setup=cmd=="setup";
            type=setup ? UVC_EVENT_SETUP : UVC_EVENT_DATA;
            if (arg.empty() || arg.size()%2 || arg.size()>120 || (setup && arg.size()!=16) ||
                arg.find_first_not_of("0123456789abcdefABCDEF")!=std::string::npos) return false;
            auto *p=setup ? reinterpret_cast<uint8_t *>(&e.req) : e.data.data;
            if (!setup) e.data.length=arg.size()/2;
            for (size_t i=0; i<arg.size(); i+=2)
                p[i/2]=std::stoul(arg.substr(i,2),nullptr,16);
        } else if (!arg.empty()) return false;
        else if (cmd=="hs") { type=UVC_EVENT_CONNECT; e.speed=USB_SPEED_HIGH; }
        else if (cmd=="on") type=UVC_EVENT_STREAMON;
        else if (cmd=="off") type=UVC_EVENT_STREAMOFF;
        else if (cmd=="unplug") type=UVC_EVENT_DISCONNECT;
        else return false;
        if (!stream.event(type,e,reply)) {
            std::cerr<<"reject "<<cmd<<" response="<<reply.length<<'\n';
            return false;
        }
        if (type==UVC_EVENT_SETUP && (e.req.bRequestType&0x80)) {
            std::cout<<"reply=";
            for (int i=0; i<reply.length; ++i) printf("%02x",reply.data[i]);
            std::cout<<'\n';
        }
    }
    return seen && !in.bad() && stream.idle();
}

void test(int n) {
    Stream s(1,n);
    uvc_event e{};
    uvc_request_data reply{};
    auto event=[&](unsigned type) { return s.event(type,e,reply); };
    auto setup=[&](int selector,int op,int len) {
        e.req={uint8_t(op==UVC_SET_CUR ? 0x21 : 0xa1),uint8_t(op),
               htole16(selector<<8),htole16(1),htole16(len)};
        return event(UVC_EVENT_SETUP);
    };
    auto data=[&](Control c,int len) {
        e.data.length=len;
        memcpy(e.data.data,&c,n);
        return event(UVC_EVENT_DATA);
    };
    auto set=[&](int selector,Control c) {
        return setup(selector,UVC_SET_CUR,n) && data(c,n);
    };
    e.speed=USB_SPEED_FULL;
    assert(!event(UVC_EVENT_CONNECT) && !event(UVC_EVENT_STREAMON));
    e.speed=USB_SPEED_HIGH;
    assert(event(UVC_EVENT_CONNECT));
    assert(!setup(probe,UVC_SET_CUR,n-1) && reply.length<0);
    assert(!data(control(1),n));
    assert(setup(probe,UVC_SET_CUR,n) && !data(control(1),-1));
    assert(setup(probe,UVC_GET_LEN,2) && reply.data[0]==n && !reply.data[1]);
    assert(setup(probe,UVC_GET_INFO,1) && reply.data[0]==3);
    assert(setup(probe,UVC_GET_MAX,n) && reply.data[3]==2);
    assert(setup(probe,UVC_GET_DEF,n) && reply.data[3]==1);
    assert(!set(commit,control(1)) && !event(UVC_EVENT_STREAMON));
    auto bad=control(1);
    bad.dwFrameInterval=htole32(333333);
    assert(!set(probe,bad));
    bad=control(1);
    bad.bFormatIndex=2;
    assert(!set(probe,bad));
    bad=control(1);
    bad.dwMaxPayloadTransferSize=htole32(3072);
    assert(!set(probe,bad));
    for (unsigned i : {1u,2u}) {
        assert(set(probe,control(i)) && setup(probe,UVC_GET_CUR,n) && reply.data[3]==i);
        assert(!set(commit,control(3-i)) && !event(UVC_EVENT_STREAMON));
        assert(set(commit,control(i)) && event(UVC_EVENT_STREAMON));
        assert(!set(probe,control(1)) && !event(UVC_EVENT_STREAMON));
        auto a=s.produce(), b=s.produce(), c=s.produce();
        assert(a && b && c && !s.produce() && !s.release(a,true));
        auto p=s.payload(a);
        assert(p && p->size()==modes[i-1].bytes() && (*p)[1]==128 && (*p)[3]==128);
        assert(s.release(b,false) && !s.release(b,false));
        auto d=s.produce();
        assert(d && d!=b && !s.release(b,false));
        assert(event(UVC_EVENT_STREAMOFF) && !s.produce() && !event(UVC_EVENT_STREAMON));
        assert(s.release(c,true) && s.release(a,false) && s.release(d,true));
        assert(event(UVC_EVENT_STREAMON));
        auto last=s.produce();
        assert(last && event(UVC_EVENT_DISCONNECT));
        e.speed=USB_SPEED_HIGH;
        assert(!event(UVC_EVENT_CONNECT) && s.release(last,true));
        assert(event(UVC_EVENT_CONNECT) && !event(UVC_EVENT_STREAMON));
    }
    assert(s.idle());
}

}

int main(int argc,char **argv) {
    if (argc==2 && !strcmp(argv[1],"--selftest")) {
        assert(modes[0].fits() && modes[1].fits());
        assert((!Mode{640,480}.fits() && !Mode{1920,1080}.fits(333333)));
        test(26);
        test(34);
        puts("HS 1024x8000 YUYV, VS controls 26/34, lifecycle and stale returns OK");
        return 0;
    }
    uint64_t iface,n;
    if (argc!=4 || strcmp(argv[1],"--replay") || !number(argv[2],iface) || iface>255 ||
        !number(argv[3],n) || (n!=26 && n!=34)) {
        std::cerr<<"--selftest | --replay VS_INTERFACE CONTROL_SIZE < events\n";
        return 2;
    }
    Stream stream(iface,n);
    return replay(std::cin,stream) ? 0 : 1;
}
