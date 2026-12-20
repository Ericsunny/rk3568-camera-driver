#pragma once
#include <stdint.h>
struct Feedback {
    int id, frame, kbps, age_ms;
    int64_t done_us;
    int idr_wire;
};
struct AccessUnit {
    int frame, bytes, driver;
    int64_t source_us;
};
