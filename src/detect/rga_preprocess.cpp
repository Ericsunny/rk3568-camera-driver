#include "rga_preprocess.hpp"
#include <cstddef>
#include <rga/im2d.h>
#include <rga/rga.h>
#include <climits>
#include <cstdio>
#include <cstring>

namespace camera {
static void letterbox_size(unsigned sw, unsigned sh, int tw, int th, int *rw, int *rh)
{
	if ((unsigned long long)sw * (unsigned)th > (unsigned long long)sh * (unsigned)tw) {
		*rw = tw;
		*rh = (int)((unsigned long long)sh * (unsigned)tw / sw);
	} else {
		*rh = th;
		*rw = (int)((unsigned long long)sw * (unsigned)th / sh);
	}
	*rw &= ~1;
	*rh &= ~1;
}

static void pad_rgb(unsigned char *rgb, int tw, int th, int rw, int rh)
{
	int x = (tw - rw) / 2, y = (th - rh) / 2, row;
	size_t stride = (size_t)tw * 3;

	for (row = rh - 1; row >= 0; row--) {
		unsigned char *dst = rgb + (size_t)(row + y) * stride;
		memmove(dst + x * 3, rgb + (size_t)row * stride, (size_t)rw * 3);
		memset(dst, 114, (size_t)x * 3);
		memset(dst + (x + rw) * 3, 114, (size_t)(tw - x - rw) * 3);
	}
	memset(rgb, 114, (size_t)y * stride);
	memset(rgb + (size_t)(y + rh) * stride, 114, (size_t)(th - y - rh) * stride);
}

int Preprocessor::scale(const void *nv12, unsigned width, unsigned height, unsigned stride,
                        int source_fd, unsigned char *rgb, rknn_context context,
                        rknn_tensor_mem *target, bool prefilled)
{
    if (!rgb || (!nv12 && source_fd < 0) || !width || !height || stride < width ||
        (width & 1) || (height & 1) || height > INT_MAX || stride > INT_MAX) return -1;
    int rw, rh;
    letterbox_size(width,height,side,side,&rw,&rh);
    if (rw < 2 || rh < 2) return -1;
    auto src = source_fd >= 0
        ? wrapbuffer_fd_t(source_fd,width,height,stride,height,RK_FORMAT_YCbCr_420_SP)
        : wrapbuffer_virtualaddr_t(const_cast<void*>(nv12),width,height,stride,height,RK_FORMAT_YCbCr_420_SP);
    IM_STATUS status;
    if (target) {
        if (target->fd < 0 || target->size < rgb_size || target->virt_addr != rgb) return -1;
        if (last_width_ != rw || last_height_ != rh) {
            if (prefilled && last_width_) return -1;
            if (!prefilled) {
                if (rknn_mem_sync(context,target,RKNN_MEMORY_SYNC_FROM_DEVICE)) return -1;
                std::memset(rgb,114,rgb_size);
                if (rknn_mem_sync(context,target,RKNN_MEMORY_SYNC_TO_DEVICE)) return -1;
            }
            last_width_ = rw;
            last_height_ = rh;
        }
        auto dst = wrapbuffer_fd_t(target->fd,side,side,side,side,RK_FORMAT_RGB_888);
        im_rect rect{};
        rect.x = (side-rw)/2; rect.y = (side-rh)/2;
        rect.width = rw; rect.height = rh;
        status = improcess(src,dst,{}, {},rect,{},IM_SYNC);
    } else {
        auto dst = wrapbuffer_virtualaddr_t(rgb,rw,rh,side,side,RK_FORMAT_RGB_888);
        status = imresize_t(src,dst,0,0,0,1);
    }
    if (status != IM_STATUS_SUCCESS) {
        std::fprintf(stderr,"RGA failed: %s\n",imStrError_t(status));
        return -1;
    }
    if (!target) pad_rgb(rgb,side,side,rw,rh);
    else if (!prefilled && rknn_mem_sync(context,target,RKNN_MEMORY_SYNC_FROM_DEVICE)) return -1;
    return 0;
}
} // namespace camera
