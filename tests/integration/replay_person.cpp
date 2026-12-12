// Offline regression. Reuse the recorded main stream and original packet clock.
// No camera, IPC, sidepath timing or file publication is simulated as hardware.
#include "../../src/detect/rknn_session.h"
extern "C" {
#include "../../src/event/preroll.h"
#include "../../src/event/policy.h"
}
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
struct History {
    preroll h{};
    ~History() { preroll_clear(&h); }
};
struct Session {
    detector* handle=nullptr;
    ~Session() { detector_close(&handle); }
};
struct Phase {
    event_policy policy{};
    int streak=0, sampled=0, hits=0, longest=0, opened=0;
    uint64_t last=0;
};
void require(bool value,const char *reason) {
    if (!value) throw std::runtime_error(reason);
}
}
int main(int argc,char** argv) try {
    require(argc==5,"replay_person MODEL RAW.h264 PACKETS.csv FRAMES.nv12");
    std::ifstream raw(argv[2],std::ios::binary),table(argv[3]),video(argv[4],std::ios::binary);
    std::string line;
    require(raw && video && std::getline(table,line) &&
        line=="frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start","inputs");
    Session d;
    detector_config cfg{argv[1],0.45f,0.35f,1,1,0};
    require(!detector_open(&d.handle,&cfg) && !detector_prefill(d.handle,1),"model");
    History ring;
    Phase phase[2]{};
    std::array<unsigned char,640*360*3/2> nv12{};
    unsigned count=0,first=0;
    uint64_t origin=0,prior=0;
    std::cout<<"seq,offset_ms,phase,hit,score,streak,pre_seq,decision0,decision1\n";
    while (std::getline(table,line)) {
        unsigned seq,index,bytes,key;
        double media,capture;
        char extra;
        require(++count<=2000 && std::sscanf(line.c_str(),"%u,%u,%lf,%lf,%u,%u%c",
            &seq,&index,&media,&capture,&bytes,&key,&extra)==6 && !index &&
            bytes && bytes<=1024*1024 && key<=1 && std::isfinite(media) &&
            media>=0 && media<1e12 && capture==media,"row");
        const uint64_t now=std::llround(media*1000000.);
        if (count==1) { first=seq; origin=now; require(key,"missing IDR"); }
        require(first+count-1==seq && now>prior && (!prior || now-prior<100000000),"discontinuity");
        prior=now;
        rec packet{};
        packet.len=static_cast<int>(bytes);
        packet.key=key; packet.seq=packet.driver_seq=seq; packet.epoch=1; packet.media_ns=now;
        std::unique_ptr<unsigned char,decltype(&std::free)> data(
            static_cast<unsigned char*>(std::malloc(bytes)),std::free);
        require(data && raw.read(reinterpret_cast<char*>(data.get()),bytes),"truncated H.264");
        packet.data=data.get();
        require(!preroll_push(&ring.h,packet,64u<<20,30),"preroll");
        data.release();
        require(bool(video.read(reinterpret_cast<char*>(nv12.data()),nv12.size())),"missing NV12");
        ep_detection det{};
        require(!detector_scale(d.handle,nv12.data(),640,360,640,-1,0) &&
                !detector_run(d.handle,0,0,&det),"RGA or RKNN");
        const int pre=preroll_start(&ring.h,3,nullptr);
        int decisions[2]={};
        for (unsigned i=0;i<2;i++) {
            auto& s=phase[i];
            bool sampled=(seq&1u)==i;
            if (sampled) {
                ++s.sampled;
                if (det.hit) { ++s.hits; s.last=now; }
                s.streak=event_streak(s.streak,det.hit);
                if (s.longest<s.streak) s.longest=s.streak;
            }
            event_input in{};
            in.now_ns=now; in.hit_ns=s.last; in.post_ns=2000000000;
            in.ready=pre>=0; in.writable=1;
            in.request=sampled && s.streak>=3;
            in.new_episode=sampled && s.streak==3;
            auto a=event_step(&s.policy,in);
            decisions[i]=a.action;
            if (a.action==EVENT_OPEN) { ++s.opened; event_opened(&s.policy,now); }
            if (a.action==EVENT_END) event_ended(&s.policy,a.reason,now,2,0);
        }
        std::cout<<seq<<","<<(now-origin)/1000000.0<<","<<(seq&1u)<<","<<det.hit<<","
                 <<det.score<<","<<phase[seq&1u].streak<<","
                 <<(pre<0?-1:static_cast<int>(preroll_at(&ring.h,pre)->seq))<<","
                 <<decisions[0]<<","<<decisions[1]<<"\n";
    }
    require(count && table.eof() && !table.bad() && raw.peek()==EOF && video.peek()==EOF &&
            !raw.bad() && !video.bad() && !ring.h.gaps && std::cout.good(),"input length or gap");
    for (int i=0;i<2;i++) {
        auto& s=phase[i];
        std::cerr<<"frames="<<count<<" phase="<<i<<" sampled="<<s.sampled
                 <<" hits="<<s.hits<<" max_streak="<<s.longest<<" opened="<<s.opened
                 <<" ended="<<s.policy.ended<<" pre_rejected="<<s.policy.gap_rejections
                 <<" active_at_eof="<<(s.policy.phase==EVENT_RECORDING)<<"\n";
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr<<"[replay] "<<e.what()<<"\n";
    return 1;
}
