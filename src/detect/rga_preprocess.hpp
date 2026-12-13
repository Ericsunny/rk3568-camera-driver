#pragma once
#include <rknn_api.h>

namespace camera {
constexpr int side = 640;
constexpr unsigned rgb_size = side * side * 3;

// Per producer. No device handle, tensor or mapping is owned here.
class Preprocessor {
    int last_width_ = 0, last_height_ = 0;
public:
    int scale(const void *nv12, unsigned width, unsigned height, unsigned stride,
              int source_fd, unsigned char *rgb, rknn_context context,
              rknn_tensor_mem *target, bool prefilled);
};
} // namespace camera
