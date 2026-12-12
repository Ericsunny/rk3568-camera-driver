#include "rknn_session.h"
#include "rga_preprocess.hpp"
#include "yolo.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <sys/stat.h>

namespace {
using camera::rgb_size;
using camera::side;

struct Context {
    rknn_context id{};
    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context() { if (id) rknn_destroy(id); }

    int load(const char* path) {
        std::unique_ptr<FILE,decltype(&fclose)> file(std::fopen(path,"rb"),&fclose);
        struct stat st{};
        if (!file || fstat(fileno(file.get()),&st) || st.st_size <= 0 ||
            static_cast<uint64_t>(st.st_size) > UINT32_MAX) return -1;
        auto size=static_cast<uint32_t>(st.st_size);
        std::unique_ptr<unsigned char[]> data(new(std::nothrow) unsigned char[size]);
        if (!data || std::fread(data.get(),1,size,file.get())!=size) return -1;
        rknn_context created{};
        if (rknn_init(&created,data.get(),size,0,nullptr)!=RKNN_SUCC || !created) return -1;
        id=created;
        return 0;
    }
};

struct TensorDeleter {
    rknn_context id{};
    void operator()(rknn_tensor_mem* m) const noexcept { rknn_destroy_mem(id,m); }
};

struct Input {
    std::unique_ptr<rknn_tensor_mem,TensorDeleter> tensor;
    std::unique_ptr<unsigned char[]> copy;
    unsigned char *pixels() const {
        return tensor ? static_cast<unsigned char*>(tensor->virt_addr) : copy.get();
    }
    bool allocate(rknn_context id,bool shared) {
        if (!shared) {
            copy.reset(new(std::nothrow) unsigned char[rgb_size]);
            return copy!=nullptr;
        }
        tensor.get_deleter().id=id;
        tensor.reset(rknn_create_mem(id,rgb_size));
        return tensor && tensor->virt_addr && tensor->fd>=0 && tensor->size>=rgb_size;
    }
};

// If validation fails after outputs_get, release before leaving this frame.
// On the success path the release result is checked explicitly.
class Outputs {
    rknn_context id_;
    bool held_=false;
public:
    rknn_output data[YOLO_OUTPUTS]{};
    explicit Outputs(rknn_context id) : id_(id) {}
    Outputs(const Outputs&) = delete;
    Outputs& operator=(const Outputs&) = delete;
    bool get() {
        for (unsigned i=0;i<YOLO_OUTPUTS;i++) data[i].index=i;
        held_=rknn_outputs_get(id_,YOLO_OUTPUTS,data,nullptr)==RKNN_SUCC;
        return held_;
    }
    int release() {
        if (!held_) return 0;
        held_=false;
        return rknn_outputs_release(id_,YOLO_OUTPUTS,data);
    }
    ~Outputs() { release(); }
};
} // namespace

struct detector {
    // Reverse destruction order keeps context alive for both tensor deleters.
    Context context;
    Input input[2];
    camera::Preprocessor prep;
    rknn_tensor_attr native{}, outputs[YOLO_OUTPUTS]{};
    unsigned slots=1, diagnostics=0;
    bool prefilled=false, contiguous=false, selfcheck=false;
    float threshold=0, score=0;

    int bind(rknn_tensor_mem* tensor) const {
        auto attr=native;
        attr.type=RKNN_TENSOR_UINT8;
        attr.fmt=RKNN_TENSOR_NHWC;
        attr.pass_through=0;
        return rknn_set_io_mem(context.id,tensor,&attr);
    }
    int start(const detector_config& cfg) {
        if (context.load(cfg.model)) return -1;
        auto id=context.id;
        if (rknn_query(id,RKNN_QUERY_NATIVE_INPUT_ATTR,&native,sizeof native) ||
            native.n_dims!=4 || native.dims[0]!=1 || native.dims[1]!=side ||
            native.dims[2]!=side || native.dims[3]!=3 || native.fmt!=RKNN_TENSOR_NHWC)
            return -1;
        if (cfg.shared && (native.type!=RKNN_TENSOR_INT8 || native.zp!=-128 ||
            native.qnt_type!=RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC || !std::isfinite(native.scale) ||
            std::fabs(native.scale-1.0f/255.0f)>0.000001f || native.size_with_stride!=rgb_size ||
            (native.w_stride && native.w_stride!=side) || (native.h_stride && native.h_stride!=side)))
            return -1;
        if (!input[0].allocate(id,cfg.shared) || (cfg.shared && bind(input[0].tensor.get()))) return -1;
        rknn_input_output_num io{};
        if (rknn_query(id,RKNN_QUERY_IN_OUT_NUM,&io,sizeof io) ||
            io.n_input!=1 || io.n_output!=YOLO_OUTPUTS) return -1;
        for (unsigned k=0;k<YOLO_OUTPUTS;k++) {
            auto& a=outputs[k];
            a.index=k;
            const unsigned grid=80u>>(k/3);
            const unsigned channels=k%3==0 ? 64 : k%3==1 ? 80 : 1;
            if (rknn_query(id,RKNN_QUERY_OUTPUT_ATTR,&a,sizeof a) ||
                a.n_dims!=4 || a.fmt!=RKNN_TENSOR_NCHW || a.type!=RKNN_TENSOR_INT8 ||
                a.qnt_type!=RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC ||
                !std::isfinite(a.scale) || a.scale<=0 || a.zp < -128 || a.zp > 127 ||
                a.dims[0]!=1 || a.dims[1]!=channels || a.dims[2]!=grid || a.dims[3]!=grid ||
                a.size!=channels*grid*grid) return -1;
        }
        threshold=std::min(cfg.score,cfg.object_threshold);
        score=cfg.score;
        contiguous=cfg.contiguous;
        selfcheck=cfg.selfcheck;
        if (cfg.shared) std::puts(">>> NPU 输入: dmabuf UINT8 RGB, runtime 转换已启用");
        std::printf(">>> NPU 就绪 %dx%d nout=%u\n",side,side,io.n_output);
        return 0;
    }
};

int detector_open(detector **out,const detector_config *cfg)
{
    if (!out || *out || !cfg || !cfg->model ||
        !std::isfinite(cfg->score) || cfg->score<0 || cfg->score>1 ||
        !std::isfinite(cfg->object_threshold) || cfg->object_threshold<0 ||
        cfg->object_threshold>1) return -1;
    std::unique_ptr<detector> s(new(std::nothrow) detector);
    if (!s || s->start(*cfg)) {
        std::fprintf(stderr,"RKNN model, tensor layout or input binding failed\n");
        return -1;
    }
    *out=s.release();
    return 0;
}

void detector_close(detector **s)
{
    if (s) { delete *s; *s=nullptr; }
}

int detector_prefill(detector *s,unsigned slots)
{
    if (!s || !slots || slots>2 || s->prefilled || !s->input[0].tensor) return -1;
    const auto id=s->context.id;
    if (slots==2 && !s->input[1].allocate(id,true)) return -1;
    for (unsigned i=0;i<slots;i++) {
        auto *mem=s->input[i].tensor.get();
        if (slots==2 && rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_FROM_DEVICE)) return -1;
        std::memset(mem->virt_addr,114,rgb_size);
        if (rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_TO_DEVICE)) return -1;
    }
    s->prefilled=true;
    s->slots=slots;
    return 0;
}

int detector_scale(detector *s,const void *nv12,unsigned width,unsigned height,
                   unsigned stride,int fd,unsigned slot)
{
    if (!s || slot>=s->slots) return -1;
    auto& in=s->input[slot];
    return s->prep.scale(nv12,width,height,stride,fd,in.pixels(),s->context.id,
                         in.tensor.get(),s->prefilled);
}

int detector_run(detector *s,unsigned slot,int bind,ep_detection *out)
{
    if (!s || !out || slot>=s->slots) return -1;
    *out={};
    const auto id=s->context.id;
    auto *mem=s->input[slot].tensor.get();
    auto *rgb=s->input[slot].pixels();
    if (mem && bind && (s->bind(mem) || rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_FROM_DEVICE))) return -1;
    ep_detection d{};
    unsigned long sum=0;
    for (size_t i=0;i<rgb_size;i+=64) sum+=rgb[i];
    d.mean=static_cast<double>(sum)/(rgb_size/64);
    if (s->selfcheck) d.input_hash=ep_hash(UINT64_C(1469598103934665603),rgb,rgb_size);
    if (s->diagnostics<3)
        std::fprintf(stderr,"[npu] in: sz=%u mean=%.1f rgb0=%u/%u/%u type=UINT8 pass_through=0\n",
                     rgb_size,d.mean,rgb[0],rgb[1],rgb[2]);
    if (mem) {
        if (rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_TO_DEVICE)) return -1;
    } else {
        rknn_input in{};
        in.buf=rgb;
        in.size=rgb_size;
        in.type=RKNN_TENSOR_UINT8;
        in.fmt=RKNN_TENSOR_NHWC;
        if (rknn_inputs_set(id,1,&in)) return -1;
    }
    if (rknn_run(id,nullptr)) return -1;
    Outputs outputs(id);
    if (!outputs.get()) return -1;
    yolo_plane planes[YOLO_OUTPUTS]{};
    if (s->selfcheck) d.output_hash=UINT64_C(1469598103934665603);
    for (unsigned k=0;k<YOLO_OUTPUTS;k++) {
        const auto& a=s->outputs[k];
        const auto& buffer=outputs.data[k];
        if (!buffer.buf || buffer.size<a.size) return -1;
        planes[k]={static_cast<const int8_t*>(buffer.buf),buffer.size,
                   a.dims[1],a.dims[2],a.dims[3],a.zp,a.scale};
        if (s->selfcheck) d.output_hash=ep_hash(d.output_hash,buffer.buf,a.size);
    }
    if (s->diagnostics++<2) {
        auto p=planes[0].data;
        std::fprintf(stderr,"[npu] out0 size=%u b0..b7=%d %d %d %d %d %d %d %d\n",
                     planes[0].bytes,p[0],p[1],p[2],p[3],p[4],p[5],p[6],p[7]);
    }
    yolo_box boxes[YOLO_LIMIT];
    d.nd=yolo_decode(planes,YOLO_OUTPUTS,s->contiguous,s->threshold,boxes,YOLO_LIMIT,&d.maxscore);
    if (d.nd<0 || outputs.release()!=RKNN_SUCC) return -1;
    for (int i=0;i<d.nd;i++) {
        if (boxes[i].cls==0 && boxes[i].score>=s->score) {
            d.hit=1;
            d.score=boxes[i].score;
            break;
        }
    }
    *out=d;
    return 0;
}
