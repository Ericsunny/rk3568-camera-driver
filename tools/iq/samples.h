#pragma once
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>

namespace iq {
inline void require(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(message);
}

template<class T=unsigned>
T number(const std::string& s) {
    T v=0;
    const auto end=s.data()+s.size();
    auto r=std::from_chars(s.data(),end,v);
    require(r.ec==std::errc() && r.ptr==end, "expected unsigned integer");
    return v;
}

template<class T>
void nullable(std::ostream& out, const std::optional<T>& value) {
    if (value) out<<*value; else out<<"null";
}

struct Sample {
    unsigned epoch=0, seq=0, x=0, y=0;
    uint32_t driver=0;
    uint64_t ns=0;
    std::optional<double> exposure, analogue, digital;

    void write(std::ostream& out) const {
        if (ns) out<<",\"epoch\":"<<epoch<<",\"frame_seq\":"<<seq
                   <<",\"driver_sequence\":"<<driver<<",\"capture_ns\":"<<ns;
        out<<",\"exposure_us\":";
        nullable(out,exposure);
        out<<",\"analogue_gain\":";
        nullable(out,analogue);
        out<<",\"digital_gain\":";
        nullable(out,digital);
    }
};

// No quoted fields. Each row denotes controls already associated with the
// visible sensor frame, never a request-time reading or an inferred value.
class Samples {
    std::ifstream file;
    Sample last{};
    bool tracking, positions_only=false;

    std::string line() {
        char data[512];
        require(bool(file.getline(data,sizeof data)), "missing or oversized samples row");
        std::string row(data);
        auto bytes=size_t(file.gcount())-(file.eof() ? 0 : 1);
        require(bytes==row.size(), "embedded NUL in samples");
        if (!row.empty() && row.back()=='\r') row.pop_back();
        return row;
    }

    static void control(const std::string& text, std::optional<double>& out) {
        if (text.empty()) return;
        char *end=nullptr;
        auto value=std::strtod(text.c_str(),&end);
        require(text.find_first_not_of("0123456789.+-eE")==std::string::npos &&
                end==text.c_str()+text.size() && std::isfinite(value) && value>0,
                "invalid exposure or gain");
        out=value;
    }
public:
    uint64_t gaps=0;

    Samples(const std::string& path,bool track) : tracking(track) {
        if (path.empty()) return;
        file.open(path);
        std::string header="epoch,frame_seq,driver_sequence,capture_ns,exposure_us,analogue_gain,digital_gain";
        if (tracking) header+=",x,y";
        require(bool(file), "cannot open samples");
        const auto actual=line();
        positions_only=tracking && actual=="index,x,y";
        require(positions_only || actual==header, "wrong CSV header");
    }

    Sample next(uint64_t index) {
        if (!file.is_open()) return {};
        auto row=line();
        std::string fields[9];
        const size_t columns=positions_only ? 3 : tracking ? 9 : 7;
        size_t start=0;
        for (size_t i=0;i<columns;++i) {
            auto pos=row.find(',',start);
            require((pos==std::string::npos)==(i+1==columns), "unexpected samples field count");
            fields[i]=row.substr(start,pos-start);
            if (pos!=std::string::npos) start=pos+1;
        }
        Sample s{};
        if (positions_only) {
            require(number<uint64_t>(fields[0])==index, "track index does not match input");
            s.x=number(fields[1]);
            s.y=number(fields[2]);
            return s;
        }
        s.epoch=number(fields[0]);
        s.seq=number(fields[1]);
        s.driver=number<uint32_t>(fields[2]);
        s.ns=number<uint64_t>(fields[3]);
        control(fields[4],s.exposure);
        control(fields[5],s.analogue);
        control(fields[6],s.digital);
        if (tracking) {
            s.x=number(fields[7]);
            s.y=number(fields[8]);
        }
        require(s.epoch && s.ns>last.ns, "invalid epoch or nonincreasing capture time");
        if (last.ns) {
            uint32_t step=s.driver-last.driver;
            require(s.epoch==last.epoch && s.seq==last.seq+1u && step && step<0x80000000u,
                    "changed epoch, missing metadata or driver sequence regression");
            gaps+=step-1;
        }
        last=s;
        return s;
    }

    void finish(std::ostream& out) {
        out<<",\"driver_gaps\":";
        if (!file.is_open()) { out<<"null"; return; }
        require(file.peek()==std::char_traits<char>::eof() && file.eof() && !file.bad(),
                "extra or unreadable samples");
        if (positions_only) out<<"null";
        else out<<gaps;
    }
};

struct Step {
    unsigned index=0, target=0, tolerance=0, hold=0;
    unsigned streak=0;
    bool censored=false;
    uint64_t start_ns=0, entered_ns=0;
    std::optional<uint64_t> settled, confirmed, elapsed;

    void observe(uint64_t i, double y, uint64_t ns, bool gap) {
        if (!hold || i<index || confirmed || censored) return;
        if (i==index) start_ns=ns;
        // A missing source frame may hide an earlier stable run.
        if (gap) { censored=true; return; }
        if (std::abs(y-target)>tolerance) { streak=0; return; }
        if (!streak) entered_ns=ns;
        if (++streak==hold) {
            confirmed=i;
            settled=i+1-hold;
            if (start_ns) elapsed=entered_ns-start_ns;
        }
    }

    void write(std::ostream& out) const {
        if (!hold) return;
        out<<",\"step_index\":"<<index<<",\"target\":"<<target
           <<",\"tolerance\":"<<tolerance<<",\"hold\":"<<hold
           <<",\"step_status\":\""<<(censored ? "gap" : settled ? "settled" : "unsettled")
           <<"\",\"settled_index\":";
        nullable(out,settled);
        out<<",\"confirmed_index\":";
        nullable(out,confirmed);
        out<<",\"settle_ns\":";
        nullable(out,elapsed);
    }
};
} // namespace iq
