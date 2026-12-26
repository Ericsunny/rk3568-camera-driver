// SPDX-License-Identifier: GPL-2.0
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef USE_MPP
#include "mpp_session.h"
#include <rockchip/rk_venc_cmd.h>
#include <chrono>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#endif

namespace {
constexpr int W=1920, H=1080, bytes=W*H*3/2;
struct Rect { int x, y, right, bottom, qp; };
constexpr Rect door{640,240,1280,880,-3};

bool align(Rect &r) {
    if (r.x < 0 || r.y < 0 || r.right > W || r.bottom > H ||
        r.x >= r.right || r.y >= r.bottom || r.qp < -51 || r.qp > 51) return false;
    r.x &= ~15;
    r.y &= ~15;
    r.right = (r.right+15)&~15;
    r.bottom = (r.bottom+15)&~15;
    // No hidden rows in a visible rectangle, even though the last MB is padded.
    return r.right <= W && r.bottom <= H;
}

void generate(uint8_t *p, int frame) {
    int left = (frame*13) % (W-256);
    for (int y=0; y<H; ++y)
        for (int x=0; x<W; ++x) {
            bool moving = x >= left && x < left+256 && y >= 360 && y < 740;
            unsigned u = moving ? x-left : x;
            unsigned grain = ((u*1237u ^ y*379u) * 2654435761u) >> 27;
            *p++ = (moving ? 132 : 36) + ((u/4 ^ y/5)&63) + grain;
        }
    memset(p,128,W*H/2);
}

bool raw_frames(int n, bool score) {
    std::vector<uint8_t> ref(bytes), decoded(bytes);
    for (int i=0; i<n; ++i) {
        generate(ref.data(),i);
        if (!score) {
            if (fwrite(ref.data(),1,bytes,stdout)!=bytes) return false;
            continue;
        }
        if (fread(decoded.data(),1,bytes,stdin)!=bytes) return false;
        unsigned long long sse[2]{};
        for (int j=0; j<W*H; ++j) {
            int x=j%W,y=j/W;
            bool roi=x>=door.x && x<door.right && y>=door.y && y<door.bottom;
            int d=ref[j]-decoded[j];
            sse[roi]+=d*d;
        }
        printf("%d,%llu,%llu\n",i,sse[1],sse[0]);
    }
    return (!score || (getchar()==EOF && !ferror(stdin))) && !fflush(stdout);
}

#ifdef USE_MPP
static_assert(sizeof(MppEncROIRegion)==16 && sizeof(MppEncROICfg)==16 &&
              offsetof(MppEncROIRegion,quality)==10 && offsetof(MppEncROICfg,regions)==8);

// No recycling while the HAL (including re-encode) could still use our pointer.
class Session {
    MppEncROIRegion region{};
    MppEncROICfg cfg{1,&region};
    int64_t pending=-1;
public:
    encoder_session enc{};
    Session() = default;
    Session(const Session&)=delete;
    Session &operator=(const Session&)=delete;
    ~Session() { encoder_close(&enc); }
    bool attach(MppFrame frame, bool on, int64_t pts) {
        Rect r=door;
        if (pending!=-1 || pts<0 || !align(r)) return false;
        region.x=r.x;
        region.y=r.y;
        region.w=r.right-r.x;
        region.h=r.bottom-r.y;
        region.area_map_en=1;
        region.abs_qp_en=0;
        region.quality=r.qp;
        MppMeta m=mpp_frame_get_meta(frame);
        if (!m || mpp_meta_set_ptr(m,KEY_ROI_DATA,on ? &cfg : nullptr)!=MPP_OK) return false;
        pending=pts;
        return true;
    }
    bool returned(int64_t pts) {
        if (pending<0 || pending!=pts) return false;
        pending=-1;
        return true;
    }
};

bool meta_test() {
    Session s;
    for (bool on : {true,false,true}) {
        MppFrame f=nullptr;
        if (mpp_frame_init(&f)!=MPP_OK || !f) return false;
        void *ptr=&s;
        bool ok=s.attach(f,on,8) && !s.attach(f,!on,9) && !s.returned(9) &&
                mpp_frame_has_meta(f) &&
                mpp_meta_get_ptr(mpp_frame_get_meta(f),KEY_ROI_DATA,&ptr)==MPP_OK;
        auto *cfg=static_cast<MppEncROICfg *>(ptr);
        if (ok && on) {
            ok=cfg && cfg->number==1 && cfg->regions && cfg->regions->quality==-3 &&
               !cfg->regions->abs_qp_en && cfg->regions->area_map_en &&
               cfg->regions->x==640 && cfg->regions->y==240 &&
               cfg->regions->w==640 && cfg->regions->h==640;
        } else if (ok) ok=!ptr;
        mpp_frame_deinit(&f);
        if (!ok || !s.returned(8) || s.returned(8)) return false;
    }
    puts("MPP frame metadata on/off/on and pending guard OK");
    return true;
}

using Clock=std::chrono::steady_clock;
long long us(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration_cast<std::chrono::microseconds>(end-start).count();
}
bool encode(FILE *stream, FILE *log, int n, bool on) {
    Session s;
    auto &e=s.enc;
    if (encoder_open(&e,W,H,W,4000,30,15,1) ||
        mpp_buffer_get(e.grp,&e.fbuf,W*1088*3/2)!=MPP_OK || !e.fbuf) return false;
    auto *p=static_cast<uint8_t *>(mpp_buffer_get_ptr(e.fbuf));
    int fd=mpp_buffer_get_fd(e.fbuf);
    if (!p || fd<0) return false;
    for (int i=0; i<n; ++i) {
        dma_buf_sync sync{DMA_BUF_SYNC_WRITE|DMA_BUF_SYNC_START};
        if (ioctl(fd,DMA_BUF_IOCTL_SYNC,&sync)) return false;
        generate(p,i);
        sync.flags=DMA_BUF_SYNC_WRITE|DMA_BUF_SYNC_END;
        if (ioctl(fd,DMA_BUF_IOCTL_SYNC,&sync)) return false;
        RK_S64 pts=i*1000000LL/30;
        MppFrame f=nullptr;
        if (encoder_prepare(&e,e.fbuf,pts,&f)) return false;
        if (!s.attach(f,on,pts)) { mpp_frame_deinit(&f); return false; }
        auto begin=Clock::now();
        if (encoder_submit(&e,f)!=MPP_OK) {
            if (e.shared_frame!=f) mpp_frame_deinit(&f);
            return false;
        }
        MppPacket pkt=nullptr;
        if (encoder_packet(&e,&pkt)!=MPP_OK) return false;
        auto packet=Clock::now();
        size_t len=mpp_packet_get_length(pkt);
        bool ok=len && mpp_packet_get_pts(pkt)==pts &&
                !encoder_return(&e,e.fbuf,pts) && s.returned(pts);
        auto done=Clock::now();
        // Packet stays owned until written. No next submit before deinit.
        ok=ok && fwrite(mpp_packet_get_pos(pkt),1,len,stream)==len;
        mpp_packet_deinit(&pkt);
        if (!ok || fprintf(log,"%d,%d,%lld,%zu,%lld,%lld\n",
                i,on,(long long)pts,len,us(begin,packet),us(begin,done))<0) return false;
    }
    return e.input_returned==static_cast<unsigned>(n);
}
#endif
}

int main(int argc, char **argv) {
    if (argc==2 && !strcmp(argv[1],"--selftest")) {
        Rect r{655,255,1279,879,-3};
        assert(align(r) && r.x==640 && r.y==240 && r.right==1280 && r.bottom==880);
        for (Rect bad : {Rect{-1,0,1,1,0}, Rect{1,0,1,1,0}, Rect{0,0,1,H,0},
                         Rect{0,0,1,1,52}, Rect{0,0,1,1,-52}, Rect{0,0,W+1,1,0}})
            assert(!align(bad));
        puts("ROI geometry OK");
#ifdef USE_MPP
        if (!meta_test()) return 1;
#endif
        return 0;
    }
    if (argc>=3) {
        char *end;
        long n=strtol(argv[2],&end,10);
        if (*end || n<1 || n>3600) return 2;
        if (argc==3 && (!strcmp(argv[1],"--source") || !strcmp(argv[1],"--score")))
            return raw_frames(n,!strcmp(argv[1],"--score")) ? 0 : 1;
#ifdef USE_MPP
        if (argc==6 && !strcmp(argv[1],"--encode") &&
            (!strcmp(argv[3],"on") || !strcmp(argv[3],"off"))) {
            FILE *f=fopen(argv[4],"wbx");
            if (!f) return 1;
            FILE *log=fopen(argv[5],"wx");
            bool ok=log && encode(f,log,n,!strcmp(argv[3],"on"));
            if (fclose(f)) ok=false;
            if (log && fclose(log)) ok=false;
            if (!ok) fprintf(stderr,"incomplete run, keep separate from valid pairs\n");
            return ok ? 0 : 1;
        }
#endif
    }
    fprintf(stderr,"--selftest | --source N | --score N (NV12 stdin)"
#ifdef USE_MPP
            " | --encode N on|off NEW.h264 NEW.csv"
#endif
            "\n");
    return 2;
}
