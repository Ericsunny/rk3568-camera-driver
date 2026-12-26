#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace iq {
struct Region { unsigned x, y, w, h; };

struct Stats {
    double mean_y, mean_u, mean_v, dark, bright, energy, mad, noise;
};

// NV12, contiguous planes with the same row pitch. Feed only visible pixels
// from the requested even-aligned rectangle into both spatial and temporal sums.
class Meter {
    unsigned pitch, height, black, white;
public:
    std::array<uint64_t,256> histogram{};
    Meter(unsigned stride, unsigned rows, bool limited)
        : pitch(stride), height(rows), black(limited ? 16 : 0),
          white(limited ? 235 : 255) {}

    Stats measure(const uint8_t *cur, const uint8_t *prev, Region r) {
        uint64_t sum=0, low=0, high=0, u=0, v=0, energy=0, abs_delta=0, square=0;
        int64_t delta=0;
        const double n=double(r.w)*r.h;
        for (unsigned j=0; j<r.h; ++j) {
            const unsigned row=(r.y+j)*pitch+r.x;
            for (unsigned i=0; i<r.w; ++i) {
                const auto pos=row+i;
                const unsigned y=cur[pos];
                ++histogram[y];
                sum+=y;
                low+=y<=black;
                high+=y>=white;
                if (i) {
                    int dx=int(y)-cur[pos-1];
                    energy+=dx*dx;
                }
                if (j) {
                    int dy=int(y)-cur[pos-pitch];
                    energy+=dy*dy;
                }
                if (prev) {
                    int d=int(y)-prev[pos];
                    delta+=d;
                    abs_delta+=std::abs(d);
                    square+=d*d;
                }
            }
        }
        for (unsigned j=0; j<r.h/2; ++j) {
            const uint8_t *uv=cur+(height+r.y/2+j)*pitch+r.x;
            for (unsigned i=0; i<r.w; i+=2) {
                u+=uv[i];
                v+=uv[i+1];
            }
        }
        // Remove a spatially uniform offset. The noise estimate assumes a
        // fixed patch with independent noise of equal variance in both frames.
        double mean_delta=delta/n;
        double variance=std::max(0.,square/n-mean_delta*mean_delta);
        return {sum/n,4*u/n,4*v/n,low/n,high/n,energy/(2*n-r.w-r.h),
                abs_delta/n,std::sqrt(variance/2)};
    }
};
} // namespace iq
