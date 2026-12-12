// Real C++ recorder entry + real device/encoder setup with deterministic calls.
#include "../../src/recorder/media.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
int scoped_main(int,char**);
namespace {
int steps,at,live,cfg,pools,buffers,fd,returned,stopped,destroyed;
bool shared;
MppApi api{};
unsigned char mem[64*64*3/2];
bool fault() { return ++steps==at; }
MPP_RET step() { return fault()?MPP_NOK:MPP_OK; }
MPP_RET control(MppCtx,MpiCmd,MppParam) { return step(); }
MPP_RET poll_task(MppCtx,MppPortType,MppPollType) { return step(); }
MPP_RET dequeue(MppCtx,MppPortType,MppTask* task) {
    if (fault()) return MPP_NOK;
    *task=(MppTask)&steps; return MPP_OK;
}
int device_io(int f,unsigned long cmd,void* arg) {
    fd=f;
    if (cmd==VIDIOC_STREAMOFF) {
        assert(!live && !cfg);
        ++stopped; return 0;
    }
    if (cmd==VIDIOC_REQBUFS && !static_cast<v4l2_requestbuffers*>(arg)->count) return 0;
    if (fault()) return -1;
    if (cmd==VIDIOC_S_FMT) {
        auto& p=static_cast<v4l2_format*>(arg)->fmt.pix_mp;
        p.num_planes=1; p.plane_fmt[0].bytesperline=64; p.plane_fmt[0].sizeimage=sizeof mem;
    } else if (cmd==VIDIOC_QUERYBUF)
        static_cast<v4l2_buffer*>(arg)->m.planes->length=sizeof mem;
    else if (cmd==VIDIOC_QBUF) ++returned;
    return 0;
}
}
extern "C" {
MPP_RET mpp_create(MppCtx *ctx,MppApi **mpi) {
    if (fault()) return MPP_NOK;
    api.control=control; api.poll=poll_task; api.dequeue=dequeue;
    *ctx=(MppCtx)&live; *mpi=&api; ++live; return MPP_OK;
}
MPP_RET mpp_init(MppCtx,MppCtxType,MppCodingType) { return step(); }
MPP_RET mpp_destroy(MppCtx) {
    assert(live==1); --live; ++destroyed; return MPP_OK;
}
MPP_RET mpp_enc_cfg_init(MppEncCfg *out) {
    if (fault()) return MPP_NOK;
    *out=(MppEncCfg)&cfg; ++cfg; return MPP_OK;
}
MPP_RET mpp_enc_cfg_deinit(MppEncCfg) { assert(cfg==1); --cfg; return MPP_OK; }
MPP_RET mpp_enc_cfg_set_s32(MppEncCfg,const char*,RK_S32) { return step(); }
MPP_RET mpp_buffer_group_get(MppBufferGroup* g,MppBufferType,MppBufferMode,const char*,const char*) {
    if (fault()) return MPP_NOK;
    ++pools; *g=(MppBufferGroup)&pools; return MPP_OK;
}
MPP_RET mpp_buffer_group_put(MppBufferGroup) { assert(pools>0); --pools; return MPP_OK; }
MPP_RET mpp_buffer_get_with_tag(MppBufferGroup,MppBuffer* b,size_t size,const char*,const char*) {
    if (fault()) return MPP_NOK;
    assert(size==sizeof mem); *b=(MppBuffer)mem; ++buffers; return MPP_OK;
}
MPP_RET mpp_buffer_put_with_caller(MppBuffer,const char*) { assert(buffers>0); --buffers; return MPP_OK; }
size_t mpp_buffer_get_size_with_caller(MppBuffer,const char*) { return sizeof mem; }
void* mpp_buffer_get_ptr_with_caller(MppBuffer,const char*) { return mem; }
int mpp_buffer_get_fd_with_caller(MppBuffer,const char*) { return STDOUT_FILENO; }
MPP_RET mpp_frame_deinit(MppFrame*) { std::abort(); }
MPP_RET mpp_packet_deinit(MppPacket*) { std::abort(); }
void detector_close(detector **d) { assert(!*d); }

int recorder_run(int,char**,recorder_media *media) {
    if (capture_open(&media->capture,"/dev/zero",64,64,4,shared,0,device_io)) return 1;
    if (encoder_open(&media->codec,64,64,64,500,15,15,shared)) {
        assert(!media->codec.ctx && !live && !cfg);
        return 1;
    }
    assert(returned==4 && live==1 && !cfg);
    if (at==-1) recorder_media_close(media);
    // No explicit close on the remaining paths; rely on the real entry's owner.
    return 0;
}
}
static int exercise(int target) {
    at=target; steps=returned=stopped=destroyed=0; fd=-1;
    int rc=scoped_main(0,nullptr);
    assert(fd>=0 && fcntl(fd,F_GETFD)<0 && errno==EBADF);
    assert(fcntl(STDOUT_FILENO,F_GETFD)>=0);
    assert(stopped==1 && !live && !cfg && !pools && !buffers && returned<=4);
    if (!rc) assert(destroyed==1 && returned==4);
    return rc;
}
int main() {
    int failures=0;
    for (int i=0;i<2;++i) {
        shared=i;
        assert(!exercise(-1) && !exercise(0));
        int limit=steps;
        for (int j=1;j<=limit;++j) { assert(exercise(j)==1); ++failures; }
    }
    std::printf("PASS %d open faults, copy and DMA-BUF, encoder before STREAMOFF, no auto-QBUF, borrowed fd retained\n",failures);
}
