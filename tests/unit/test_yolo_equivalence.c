// Differential oracle: compile the unchanged legacy decode with C and link
// the same standalone decoder object used by the C++ candidate.
#define main legacy_recorder_main
#include "../../tools/evrec.c"
#undef main
#include "../../src/detect/yolo.h"
#include <assert.h>

int main(void)
{
    rknn_tensor_attr attrs[9]={0};
    struct yolo_plane planes[9]={0};
    int8_t *data[9];
    struct dbox original[512];
    struct yolo_box actual[512];
    unsigned checks=0, boxes=0;
    for (unsigned i=0;i<9;i++) {
        unsigned grid=80u>>(i/3), channels=i%3==0?64:i%3==1?80:1;
        attrs[i].dims[1]=channels;
        attrs[i].dims[2]=attrs[i].dims[3]=grid;
        attrs[i].scale=i%3==1 ? .01f : .02f;
        attrs[i].zp=i%3==1 ? -7 : -3;
        unsigned bytes=grid*grid*channels;
        data[i]=calloc(bytes,1);
        assert(data[i]);
        planes[i]=(struct yolo_plane){data[i],bytes,channels,grid,grid,attrs[i].zp,attrs[i].scale};
    }
    // Empty, overlap, class tie, all three grids, clipped capacity and DFL.
    uint32_t seed=33;
    for (int scenario=0;scenario<10;scenario++) {
        for (unsigned i=0;i<9;i++) {
            memset(data[i],0,planes[i].bytes);
            if (i%3==0) for (unsigned j=0;j<planes[i].bytes;j++) {
                seed=1664525u*seed+1013904223u;
                data[i][j]=(int8_t)(seed>>24);
            }
        }
        if (scenario) {
            for (unsigned i=1;i<9;i+=3) {
                unsigned n=planes[i].width*planes[i].height;
                for (unsigned j=0;j<n;j+=scenario==9 ? 1 : 337) {
                    data[i][j]=67;
                    data[i][n+j]=scenario==1 ? 67 : (int8_t)(40+(j%61));
                }
                data[i][n*80-1]=105;
            }
        }
        for (int scan=0;scan<2;scan++) {
            g_side_contiguous=scan;
            int cap=scenario==2?3:512;
            float a=0,b=0;
            int n=decode_yolov8(attrs,data,original,cap,&a);
            assert(yolo_decode(planes,9,scan,g_obj_thresh,actual,cap,&b)==n && a==b);
            assert(scenario ? n>0 : n==0);
            for (int j=0;j<n;j++) {
                assert(original[j].cls==actual[j].cls && original[j].score==actual[j].score);
                assert(original[j].x1==actual[j].x1 && original[j].y1==actual[j].y1 &&
                       original[j].x2==actual[j].x2 && original[j].y2==actual[j].y2);
            }
            ++checks; boxes+=n;
        }
    }
    float peak;
    planes[2].bytes--;
    assert(yolo_decode(planes,9,1,.3f,actual,512,&peak)<0);
    planes[2].bytes++;
    planes[4].scale=NAN;
    assert(yolo_decode(planes,9,0,.3f,actual,512,&peak)<0);
    for (unsigned i=0;i<9;i++) free(data[i]);
    printf("PASS legacy vs standalone: %u cases, %u boxes, exact class/coordinates/scores/peak; short and NaN rejected\n",checks,boxes);
}
