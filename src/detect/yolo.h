#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Each view borrows a tightly packed INT8 NCHW output until decode returns.
// The pinned model has three grids, each with DFL, classes and score_sum.
struct yolo_plane {
    const int8_t *data;
    unsigned bytes, channels, height, width;
    int zp;
    float scale;
};
struct yolo_box {
    float x1, y1, x2, y2, score;
    int cls;
};
enum { YOLO_OUTPUTS = 9, YOLO_LIMIT = 512 };
int yolo_decode(const struct yolo_plane *planes, unsigned count, int contiguous,
                float threshold, struct yolo_box *out, int capacity, float *peak);
#ifdef __cplusplus
}
#endif
