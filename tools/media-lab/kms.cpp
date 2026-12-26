// SPDX-License-Identifier: GPL-2.0
// Borrow a dedicated, inherited fd. No node selection, modeset or page flip.
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>
#include <sys/mman.h>

namespace {
constexpr uint32_t w=640,h=360;
struct Layout {
    uint32_t pitch,uv;
    uint64_t size;
    bool valid() const {
        return pitch>=w && !(pitch%2) && uv==uint64_t(pitch)*h &&
               size>=uv+uint64_t(pitch)*h/2 && size<=SIZE_MAX;
    }
    void pattern(uint8_t *p) const {
        memset(p,0,size);
        for (unsigned y=0; y<h; ++y)
            for (unsigned x=0; x<w; ++x)
                p[y*pitch+x]=16+(x*219/(w-1));
        for (unsigned y=0; y<h/2; ++y) memset(p+uv+y*pitch,128,w);
    }
};

template<class T>
bool get(const drmModePropertyBlobRes &b, uint32_t offset, uint32_t index, T &out) {
    uint64_t pos=offset+uint64_t(index)*sizeof(T);
    if (pos+sizeof(T)>b.length) return false;
    memcpy(&out,static_cast<const uint8_t *>(b.data)+pos,sizeof(T));
    return true;
}
bool linear(const drmModePropertyBlobRes &blob) {
    drm_format_modifier_blob b{};
    if (!get(blob,0,0,b) || b.version!=1 || b.flags) return false;
    for (unsigned i=0; i<b.count_modifiers; ++i) {
        drm_format_modifier m{};
        if (!get(blob,b.modifiers_offset,i,m)) return false;
        if (m.modifier!=DRM_FORMAT_MOD_LINEAR) continue;
        for (unsigned j=0; j<64; ++j) {
            if (!(m.formats & (1ULL<<j))) continue;
            uint32_t fmt=0;
            if (uint64_t(m.offset)+j>=b.count_formats ||
                !get(blob,b.formats_offset,m.offset+j,fmt)) return false;
            if (fmt==DRM_FORMAT_NV12) return true;
        }
    }
    return false;
}

template<class T, class F> auto guard(T *p, F f) {
    return std::unique_ptr<T,F>(p,f);
}

class Kms {
    int fd;
    uint32_t connector,crtc,plane,fb=0;
    drm_mode_create_dumb bo{};
    uint8_t *memory=nullptr;

    bool prop(uint32_t id, uint32_t type, const char *name, uint64_t &value,
              uint32_t &key, const char *choice=nullptr) {
        auto list=guard(drmModeObjectGetProperties(fd,id,type),drmModeFreeObjectProperties);
        if (!list) return false;
        for (uint32_t i=0; i<list->count_props; ++i) {
            auto p=guard(drmModeGetProperty(fd,list->props[i]),drmModeFreeProperty);
            if (!p || strcmp(p->name,name)) continue;
            key=p->prop_id;
            value=list->prop_values[i];
            if (!choice) return true;
            for (int j=0; j<p->count_enums; ++j)
                if (!strcmp(p->enums[j].name,choice)) {
                    value=p->enums[j].value;
                    return true;
                }
            return false;
        }
        return false;
    }
public:
    Kms(int f,uint32_t c,uint32_t r,uint32_t p):fd(f),connector(c),crtc(r),plane(p){}
    bool supported() {
        if (drmSetClientCap(fd,DRM_CLIENT_CAP_ATOMIC,1)) return false;
        auto ids=guard(drmModeGetLease(fd),drmFree);
        if (!ids) return false;
        for (auto id : {connector,crtc,plane})
            if (std::find(ids->objects,ids->objects+ids->count,id)==ids->objects+ids->count)
                return false;
        auto conn=guard(drmModeGetConnectorCurrent(fd,connector),drmModeFreeConnector);
        auto r=guard(drmModeGetResources(fd),drmModeFreeResources);
        auto active=guard(drmModeGetCrtc(fd,crtc),drmModeFreeCrtc);
        auto p=guard(drmModeGetPlane(fd,plane),drmModeFreePlane);
        uint64_t value=0;
        uint32_t key=0;
        if (!conn || conn->connection!=DRM_MODE_CONNECTED || !r || !active ||
            !active->mode_valid || active->mode.hdisplay<w || active->mode.vdisplay<h ||
            !p || p->crtc_id || p->fb_id ||
            !prop(connector,DRM_MODE_OBJECT_CONNECTOR,"CRTC_ID",value,key) || value!=crtc ||
            !prop(crtc,DRM_MODE_OBJECT_CRTC,"ACTIVE",value,key) || value!=1 ||
            !prop(plane,DRM_MODE_OBJECT_PLANE,"type",value,key) || value!=DRM_PLANE_TYPE_OVERLAY)
            return false;
        int index=0;
        while (index<r->count_crtcs && r->crtcs[index]!=crtc) ++index;
        if (index==r->count_crtcs || index>=32 || !(p->possible_crtcs & (1u<<index)) ||
            std::find(p->formats,p->formats+p->count_formats,DRM_FORMAT_NV12)==p->formats+p->count_formats ||
            !prop(plane,DRM_MODE_OBJECT_PLANE,"IN_FORMATS",value,key)) return false;
        auto blob=guard(drmModeGetPropertyBlob(fd,value),drmModeFreePropertyBlob);
        return blob && linear(*blob);
    }
    bool create(Layout &l) {
        bo.width=w;
        bo.height=h*3/2;
        bo.bpp=8;
        if (drmIoctl(fd,DRM_IOCTL_MODE_CREATE_DUMB,&bo)) return false;
        l={bo.pitch,bo.pitch*h,bo.size};
        return true;
    }
    uint8_t *map() {
        drm_mode_map_dumb req{};
        req.handle=bo.handle;
        if (drmIoctl(fd,DRM_IOCTL_MODE_MAP_DUMB,&req)) return nullptr;
        void *p=mmap(nullptr,bo.size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,req.offset);
        if (p==MAP_FAILED) return nullptr;
        memory=static_cast<uint8_t *>(p);
        return memory;
    }
    bool add(Layout l) {
        uint32_t handles[4]={bo.handle,bo.handle}, pitches[4]={l.pitch,l.pitch}, offsets[4]={0,l.uv};
        uint64_t mods[4]={DRM_FORMAT_MOD_LINEAR,DRM_FORMAT_MOD_LINEAR};
        printf("NV12 LINEAR %ux%u pitch=%u uv=%u\n",w,h,l.pitch,l.uv);
        return !drmModeAddFB2WithModifiers(fd,w,h,DRM_FORMAT_NV12,handles,pitches,offsets,
                                          mods,&fb,DRM_MODE_FB_MODIFIERS);
    }
    bool test() {
        auto req=guard(drmModeAtomicAlloc(),drmModeAtomicFree);
        if (!req) return false;
        struct Field { const char *name; uint64_t v; const char *choice=nullptr; };
        Field set[]={{"FB_ID",fb},{"CRTC_ID",crtc},{"SRC_X",0},{"SRC_Y",0},
                     {"SRC_W",w<<16},{"SRC_H",h<<16},{"CRTC_X",0},{"CRTC_Y",0},
                     {"CRTC_W",w},{"CRTC_H",h},
                     {"COLOR_ENCODING",0,"ITU-R BT.601 YCbCr"},
                     {"COLOR_RANGE",0,"YCbCr limited range"}};
        for (auto &f:set) {
            uint64_t val=0;
            uint32_t key=0;
            if (!prop(plane,DRM_MODE_OBJECT_PLANE,f.name,val,key,f.choice) ||
                drmModeAtomicAddProperty(req.get(),plane,key,f.choice ? val : f.v)<0) {
                fprintf(stderr,"missing or unsupported %s\n",f.name);
                return false;
            }
        }
        return !drmModeAtomicCommit(fd,req.get(),DRM_MODE_ATOMIC_TEST_ONLY,nullptr);
    }
    bool remove() { return !drmModeRmFB(fd,fb); }
    bool unmap() { return !munmap(memory,bo.size); }
    bool destroy() {
        drm_mode_destroy_dumb req{bo.handle};
        return !drmIoctl(fd,DRM_IOCTL_MODE_DESTROY_DUMB,&req);
    }
};

template<class Device>
bool trial(Device &d) {
    Layout l{};
    if (!d.supported() || !d.create(l)) return false;
    bool ok=false;
    if (l.valid()) {
        if (auto p=d.map()) {
            l.pattern(p);
            if (d.add(l)) {
                ok=d.test();
                if (!d.remove()) ok=false;
            }
            if (!d.unmap()) ok=false;
        }
    }
    if (!d.destroy()) ok=false;
    return ok;
}

struct Fake {
    int fail, owned=0;
    std::vector<uint8_t> buf;
    explicit Fake(int n):fail(n){}
    bool supported() { return fail!=1; }
    bool create(Layout &l) {
        if (fail==2) return false;
        owned=1;
        l={672,672*h,672*h*3/2};
        if (fail==3) --l.size;
        return true;
    }
    uint8_t *map() {
        if (fail==4) return nullptr;
        owned=2;
        buf.resize(672*h*3/2);
        return buf.data();
    }
    bool add(Layout l) {
        assert(buf[0]==16 && buf[w-1]==235 && buf[w]==0 && buf[l.uv]==128);
        if (fail==5) return false;
        owned=3;
        return true;
    }
    bool test() { return fail!=6; }
    bool remove() { assert(owned==3); --owned; return fail!=7; }
    bool unmap() { assert(owned==2); --owned; return fail!=8; }
    bool destroy() { assert(owned==1); --owned; return fail!=9; }
};

void selftest() {
    for (int n=0; n<=9; ++n) {
        Fake d(n);
        assert(trial(d)==(n==0) && !d.owned);
    }
    Layout l{672,672*h+1,672*h*2};
    assert(!l.valid());
    l={638,638*h,638*h*2};
    assert(!l.valid());
    struct Formats {
        drm_format_modifier_blob b;
        uint32_t fmt[2];
        drm_format_modifier m;
    } f{{1,0,2,offsetof(Formats,fmt),1,offsetof(Formats,m)},
        {DRM_FORMAT_XRGB8888,DRM_FORMAT_NV12},{2,0,0,DRM_FORMAT_MOD_LINEAR}};
    drmModePropertyBlobRes blob{};
    blob.data=&f;
    blob.length=sizeof(f);
    assert(linear(blob));
    f.m.formats=1;
    assert(!linear(blob));
    f.m.offset=1;
    assert(linear(blob));
    f.m.modifier=DRM_FORMAT_MOD_INVALID;
    assert(!linear(blob));
    f.m.modifier=DRM_FORMAT_MOD_LINEAR;
    --blob.length;
    assert(!linear(blob));
    puts("KMS layout, modifier lookup, gradient, 9 failure/cleanup paths OK");
}
}

int main(int argc, char **argv) {
    if (argc==2 && !strcmp(argv[1],"--selftest")) {
        selftest();
        return 0;
    }
    if (argc!=6 || strcmp(argv[1],"--test-only")) {
        fprintf(stderr,"--selftest | --test-only FD CONNECTOR CRTC UNUSED_OVERLAY\n");
        return 2;
    }
    uint32_t ids[4]{};
    for (int i=0; i<4; ++i) {
        const char *s=argv[2+i];
        if (strlen(s)>10 || strspn(s,"0123456789")!=strlen(s)) return 2;
        unsigned long long n=strtoull(s,nullptr,10);
        if (!n || n>UINT32_MAX || (!i && (n<3 || n>INT32_MAX))) return 2;
        ids[i]=n;
    }
    Kms d(ids[0],ids[1],ids[2],ids[3]);
    if (!trial(d)) {
        fprintf(stderr,"unsupported route, TEST_ONLY or resource failure\n");
        return 1;
    }
    puts("TEST_ONLY accepted, no scanout requested");
    return 0;
}
