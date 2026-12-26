// Read-only NV12 measurement. A stream is complete only after the final summary.
#include "metrics.h"
#include "samples.h"
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {
using namespace iq;

struct Config {
    unsigned width, height, stride;
    bool limited=false, still=false, tracking=false;
    Region roi{};
    std::string samples;
    Step step;
    void validate(Region r) const {
        require(!((r.x|r.y|r.w|r.h)&1) && r.x<width && r.y<height &&
                r.w && r.h && r.w<=width-r.x && r.h<=height-r.y,
                "expected even NV12 crop within frame");
    }

    Config(int argc, char **argv) {
        require(argc>=5, "WIDTH HEIGHT STRIDE full|limited [--roi X Y W H | --track W H] [--static] [--samples CSV] [--step INDEX TARGET TOL HOLD]");
        width=number(argv[1]);
        height=number(argv[2]);
        stride=number(argv[3]);
        limited=std::string(argv[4])=="limited";
        require(limited || std::string(argv[4])=="full", "unknown Y range");
        require(width && height && stride>=width && stride<=16384 && width<=8192 &&
                height<=8192 && !((stride|width|height)&1) &&
                uint64_t(stride)*height<=4096u*3072u, "unsupported layout");
        roi={0,0,width,height};
        bool cropped=false;
        for (int i=5; i<argc; ++i) {
            std::string option=argv[i];
            if (option=="--roi" && !cropped && i+4<argc) {
                roi={number(argv[i+1]),number(argv[i+2]),number(argv[i+3]),number(argv[i+4])};
                i+=4;
                cropped=true;
            } else if (option=="--track" && !cropped && i+2<argc) {
                roi={0,0,number(argv[i+1]),number(argv[i+2])};
                i+=2;
                cropped=tracking=true;
            } else if (option=="--samples" && samples.empty() && i+1<argc) {
                samples=argv[++i];
                require(!samples.empty(),"missing samples path");
            } else if (option=="--step" && !step.hold && i+4<argc) {
                step.index=number(argv[++i]);
                step.target=number(argv[++i]);
                step.tolerance=number(argv[++i]);
                step.hold=number(argv[++i]);
                require(step.target<=255 && step.tolerance<=255 && step.hold,
                        "invalid target, tolerance or hold");
            } else if (option=="--static" && !still) still=true;
            else throw std::runtime_error("unknown, duplicate or incomplete argument");
        }
        validate(roi);
        require(!tracking || (!samples.empty() && !still && !step.hold),
                "track requires samples, without static or step measurements");
    }
};

void print_region(Region r) {
    std::cout<<'['<<r.x<<','<<r.y<<','<<r.w<<','<<r.h<<']';
}

void analyze(const Config& cfg) {
    Region r=cfg.roi;
    Meter meter(cfg.stride,cfg.height,cfg.limited);
    const auto size=cfg.stride*cfg.height*3/2;
    std::vector<uint8_t> frame(size), previous(size);
    Samples samples(cfg.samples,cfg.tracking);
    Step step=cfg.step;
    uint64_t count=0;
    std::cout<<std::setprecision(12);
    while (std::cin.read(reinterpret_cast<char*>(frame.data()),size)) {
        auto before=samples.gaps;
        Sample sample=samples.next(count);
        bool gap=samples.gaps!=before;
        if (cfg.tracking) {
            r.x=sample.x;
            r.y=sample.y;
            cfg.validate(r);
        }
        bool adjacent=count && !gap && !cfg.tracking;
        const auto f=meter.measure(frame.data(),adjacent ? previous.data() : nullptr,r);
        step.observe(count,f.mean_y,sample.ns,gap);
        std::cout<<"{\"kind\":\"frame\",\"index\":"<<count
                 <<",\"mean_y\":"<<f.mean_y<<",\"mean_u\":"<<f.mean_u<<",\"mean_v\":"<<f.mean_v
                 <<",\"dark_ratio\":"<<f.dark<<",\"bright_ratio\":"<<f.bright
                 <<",\"gradient_energy\":"<<f.energy<<",\"mad_y\":";
        if (adjacent) std::cout<<f.mad; else std::cout<<"null";
        std::cout<<",\"temporal_noise_y\":";
        if (adjacent && cfg.still) std::cout<<f.noise; else std::cout<<"null";
        if (cfg.tracking) {
            std::cout<<",\"roi\":";
            print_region(r);
        }
        sample.write(std::cout);
        std::cout<<"}\n";
        ++count;
        previous.swap(frame);
    }
    require(count && std::cin.eof() && !std::cin.bad() && !std::cin.gcount(),
            "empty, incomplete or unreadable frame stream");
    require(!step.hold || count>step.index,"step outside stream");
    std::ostringstream timing;
    samples.finish(timing);
    step.write(timing);
    std::cout<<"{\"kind\":\"summary\",\"frames\":"<<count<<timing.str()
             <<",\"width\":"<<cfg.width<<",\"height\":"<<cfg.height<<",\"stride\":"<<cfg.stride
             <<",\"range\":\""<<(cfg.limited ? "limited" : "full")
             <<"\",\"roi\":";
    if (cfg.tracking) std::cout<<"null"; else print_region(r);
    std::cout<<",\"pixels\":"<<count*r.w*r.h<<",\"histogram_y\":[";
    for (unsigned i=0;i<meter.histogram.size();++i)
        std::cout<<(i ? "," : "")<<meter.histogram[i];
    std::cout<<"]}\n"<<std::flush;
    require(bool(std::cout),"cannot write report");
}
} // namespace

int main(int argc, char **argv) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    try {
        analyze(Config(argc,argv));
        return 0;
    } catch (const std::exception& e) {
        std::cerr<<"camera_iq: "<<e.what()<<'\n';
        return 2;
    }
}
