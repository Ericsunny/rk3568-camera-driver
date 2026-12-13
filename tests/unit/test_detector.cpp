// SDK headers and production inference pipeline, no hardware or vendor libraries.
#include "../../src/detect/rknn_session.h"
#include "../../src/detect/rga_preprocess.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <rga/im2d.h>
#include <unistd.h>

namespace {
int calls,fail_at,contexts,tensors,leases,gets,releases,scale_calls;
bool short_output,bad_grid;
unsigned char channels[9][80*80*80];
bool fail() { return ++calls==fail_at; }
constexpr int size=camera::rgb_size;
}
extern "C" {
int rknn_init(rknn_context* id,void*,uint32_t n,uint32_t,rknn_init_extend*) {
    assert(n==4 && contexts==0);
    if (fail()) return -1;
    ++contexts; *id=42; return 0;
}
int rknn_destroy(rknn_context id) {
    assert(id==42 && contexts==1 && !tensors && !leases);
    --contexts; return 0;
}
int rknn_query(rknn_context,rknn_query_cmd cmd,void* info,uint32_t) {
    if (fail()) return -1;
    if (cmd==RKNN_QUERY_IN_OUT_NUM) {
        auto *n=static_cast<rknn_input_output_num*>(info);
        n->n_input=1; n->n_output=9;
        return 0;
    }
    auto& a=*static_cast<rknn_tensor_attr*>(info);
    a.n_dims=4; a.dims[0]=1; a.type=RKNN_TENSOR_INT8;
    a.qnt_type=RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC;
    if (cmd==RKNN_QUERY_NATIVE_INPUT_ATTR) {
        a.dims[1]=a.dims[2]=640; a.dims[3]=3;
        a.fmt=RKNN_TENSOR_NHWC; a.zp=-128; a.scale=1.f/255;
        a.size_with_stride=size;
    } else {
        unsigned k=a.index;
        assert(cmd==RKNN_QUERY_OUTPUT_ATTR && k<9);
        a.dims[1]=k%3==0?64:k%3==1?80:1;
        a.dims[2]=a.dims[3]=80u>>(k/3);
        a.size=a.dims[1]*a.dims[2]*a.dims[3];
        if (bad_grid && k==8) a.dims[3]++;
        a.fmt=RKNN_TENSOR_NCHW; a.scale=.01f;
    }
    return 0;
}
rknn_tensor_mem *rknn_create_mem(rknn_context id,uint32_t n) {
    assert(id==42 && n==size && tensors<2);
    if (fail()) return nullptr;
    auto *t=new rknn_tensor_mem{};
    t->virt_addr=new unsigned char[n];
    t->fd=10+tensors++; t->size=n;
    return t;
}
int rknn_destroy_mem(rknn_context id,rknn_tensor_mem* m) {
    assert(id==42 && contexts==1 && tensors && !leases);
    delete[] static_cast<unsigned char*>(m->virt_addr);
    delete m; --tensors; return 0;
}
int rknn_mem_sync(rknn_context,rknn_tensor_mem*,rknn_mem_sync_mode) { return fail()?-1:0; }
int rknn_set_io_mem(rknn_context,rknn_tensor_mem*,rknn_tensor_attr* a) {
    assert(a->type==RKNN_TENSOR_UINT8 && !a->pass_through);
    return fail()?-1:0;
}
int rknn_inputs_set(rknn_context,uint32_t n,rknn_input *in) {
    assert(n==1 && in->size==size && !tensors);
    auto *rgb=static_cast<unsigned char*>(in->buf);
    for (int line=0;line<640;++line)
        for (int col=0;col<640*3;++col)
            assert(rgb[line*640*3+col]==(line>=140 && line<500?42:114));
    return fail()?-1:0;
}
int rknn_run(rknn_context,rknn_run_extend*) { return fail()?-1:0; }
int rknn_outputs_get(rknn_context,uint32_t n,rknn_output* out,rknn_output_extend*) {
    assert(!leases && n==9);
    if (fail()) return -1;
    ++leases; ++gets;
    for (unsigned i=0;i<n;i++) {
        assert(out[i].index==i && !out[i].is_prealloc && !out[i].want_float);
        out[i].buf=channels[i]; out[i].size=sizeof channels[i];
    }
    channels[1][0]=80;
    if (short_output) out[8].size=1;
    return 0;
}
int rknn_outputs_release(rknn_context,uint32_t n,rknn_output*) {
    assert(leases==1 && n==9);
    --leases; ++releases; return fail()?-1:0;
}
rga_buffer_t wrapbuffer_fd_t(int fd,int w,int h,int stride,int,int) {
    rga_buffer_t b{}; b.fd=fd; b.width=w; b.height=h; b.wstride=stride; return b;
}
rga_buffer_t wrapbuffer_virtualaddr_t(void* p,int w,int h,int stride,int,int) {
    rga_buffer_t b{}; b.vir_addr=p; b.width=w; b.height=h; b.wstride=stride; return b;
}
IM_STATUS improcess(rga_buffer_t src,rga_buffer_t dst,rga_buffer_t,im_rect,im_rect rect,im_rect,int usage) {
    assert(src.fd==7 && src.wstride==672 && dst.fd>=10 && usage==IM_SYNC);
    assert(rect.width==640 && rect.height==360 && rect.y==140 && rect.x==0);
    ++scale_calls;
    return fail()?IM_STATUS_FAILED:IM_STATUS_SUCCESS;
}
IM_STATUS imresize_t(rga_buffer_t src,rga_buffer_t dst,double,double,int,int sync) {
    assert(sync==1 && src.vir_addr && dst.wstride==640 && dst.height==360);
    std::memset(dst.vir_addr,42,640*360*3);
    ++scale_calls; return fail()?IM_STATUS_FAILED:IM_STATUS_SUCCESS;
}
const char* imStrError_t(IM_STATUS) { return "test failure"; }
}

static bool exercise(const char* path,int shared,int slots,int fault) {
    calls=0; fail_at=fault;
    detector* d=nullptr;
    detector_config config{path,.45f,.35f,shared,slots==1,1};
    bool ok=!detector_open(&d,&config);
    if (ok && slots) ok=!detector_prefill(d,slots);
    for (int i=0;ok && i<(slots?slots:1);i++) {
        ok=!detector_scale(d,&calls,640,360,672,shared?7:-1,i);
        if (!ok) break;
        ep_detection result{};
        ok=!detector_run(d,i,slots!=0,&result);
        if (ok) assert(result.hit && result.nd==1 && std::fabs(result.score-.8f)<.0001f &&
                       result.input_hash && result.output_hash);
        else assert(!result.hit && !result.nd);
    }
    if (ok) {
        assert(detector_scale(d,&calls,640,360,672,7,2)<0);
        if (slots) assert(detector_scale(d,&calls,640,480,672,7,0)<0);
    }
    detector_close(&d);
    detector_close(&d);
    assert(!d && !contexts && !tensors && !leases && gets==releases);
    return ok;
}
int main() {
    char path[]="/tmp/entrance-model-XXXXXX";
    int fd=mkstemp(path);
    assert(fd>=0 && write(fd,"data",4)==4 && close(fd)==0);
    int total=0;
    for (int mode=0;mode<4;mode++) {
        int shared=mode!=0, slots=mode>1?mode-1:0;
        assert(exercise(path,shared,slots,0));
        int limit=calls;
        for (int i=1;i<=limit;i++) {
            assert(!exercise(path,shared,slots,i)); total++;
        }
        short_output=true; assert(!exercise(path,shared,slots,0)); short_output=false;
        bad_grid=true; assert(!exercise(path,shared,slots,0)); bad_grid=false;
    }
    unlink(path);
    assert(!exercise(path,1,1,0));
    std::printf("PASS copy/shared/worker/pipeline: %d injected failures, %d scales, %d/%d releases, no live resources\n",
                total,scale_calls,releases,gets);
}
