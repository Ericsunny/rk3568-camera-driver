#include "../../src/capture/frame.h"
#include <assert.h>
#include <stdio.h>

static void layout(unsigned w, unsigned h)
{
    struct v4l2_pix_format_mplane f = {.width=w,.height=h,.num_planes=1,
                                       .pixelformat=V4L2_PIX_FMT_NV12};
    size_t bytes=0;
    f.plane_fmt[0].bytesperline=w;
    f.plane_fmt[0].sizeimage=w*h*3/2;
    assert(!nv12_layout(&f,&bytes) && bytes==w*h*3/2);
    f.plane_fmt[0].sizeimage--;
    assert(nv12_layout(&f,&bytes)<0);
    f.plane_fmt[0].sizeimage++;
    f.num_planes=2;
    assert(nv12_layout(&f,&bytes)<0);
    f.num_planes=1;
    --f.width;
    assert(nv12_layout(&f,&bytes)<0);
    f.width=w;
    f.plane_fmt[0].bytesperline=UINT32_MAX;
    f.height=UINT32_MAX-1;
    assert(nv12_layout(&f,&bytes)<0);

    struct frame_slot s={0};
    struct v4l2_plane plane={.length=bytes+4096,.bytesused=bytes};
    struct v4l2_buffer b={.type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,.length=1,.sequence=317,
                          .flags=V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC,.m.planes=&plane};
    b.timestamp.tv_sec=10;
    size_t capacity=plane.length;
    for (int strict=0;strict<=1;++strict) {
        s=(struct frame_slot){0};
        plane.bytesused=bytes-1;
        assert(frame_take(&s,&b,capacity,bytes,strict)<0);
        plane.bytesused=capacity+1;
        assert(frame_take(&s,&b,capacity,bytes,strict)<0);
        plane.bytesused=bytes;
        plane.data_offset=1;
        assert(frame_take(&s,&b,capacity,bytes,strict)<0);
        plane.data_offset=0;
        b.flags|=V4L2_BUF_FLAG_ERROR;
        assert(frame_take(&s,&b,capacity,bytes,strict)<0);
        b.flags=V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        b.timestamp.tv_usec=1000000;
        assert(frame_take(&s,&b,capacity,bytes,strict)<0);
        b.timestamp.tv_usec=0;
        assert(!frame_take(&s,&b,capacity,bytes,strict));
        assert(frame_take(&s,&b,capacity,bytes,strict)<0);
        assert(frame_handoff(&s,318)<0 && !frame_handoff(&s,317));
        assert(frame_returned(&s,318)<0 && !frame_returned(&s,317));
        assert(frame_returned(&s,317)<0);
    }
    s=(struct frame_slot){0};
    b.flags=0;
    assert(frame_take(&s,&b,capacity,bytes,1)<0 && !frame_take(&s,&b,capacity,bytes,0));
    printf("PASS %ux%u NV12 padded capacity, invalid geometry/length/clock, slot ownership\n",w,h);
}

int main(void)
{
    layout(1920,1080);
    layout(640,360);
    return 0;
}
