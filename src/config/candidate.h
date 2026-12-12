#pragma once

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <map>
#include "recorder_options.h"
#include "../storage/names.h"

// Test releases use a private set of siblings. Resolve before running even
// --help: an inherited EVREC_BIN may name the live production recorder.
namespace candidate {
namespace fs = std::filesystem;

inline void check_package(const fs::path& root, const fs::path& recorder) {
    if (root != fs::canonical("/proc/self/exe").parent_path())
        throw std::runtime_error("candidate CAMERA_ROOT must be the executable directory");
    if (recorder != root / "evrec")
        throw std::runtime_error("candidate EVREC_BIN must be the sibling evrec");
    for (auto name : {"camera_demo", "resolve_camera", "evrec", "camera_service",
                      "camera_delivery", "camera_retention"}) {
        auto path = root / name;
        if (!fs::is_regular_file(path) || fs::canonical(path) != path || access(path.c_str(), X_OK))
            throw std::runtime_error("missing or redirected candidate executable: " + path.string());
    }
    for (auto name : {"final-demo.env", "imx415-isp.env", "imx415-isp-30.env", "ov8858-isp.env"}) {
        auto path = root / "config" / name;
        if (!fs::is_regular_file(path) || fs::canonical(path) != path)
            throw std::runtime_error("missing or redirected candidate profile: " + path.string());
    }
}

inline void check_output(const fs::path& root, const fs::path& run) {
    if (!event_prefix_ok((run / "event").c_str()))
        throw std::runtime_error("invalid or too long event path");
    auto parent = fs::canonical(run.parent_path());
    if (parent == "/var/lib/entrance-events" ||
        parent.string().rfind("/var/lib/entrance-events/", 0) == 0)
        throw std::runtime_error("reserved production recording directory");
    if (parent==root/"recordings" && !std::getenv("CAMERA_RETENTION_ROOT"))
        throw std::runtime_error("recordings requires CAMERA_RETENTION_ROOT");
    if (const char* archive = std::getenv("CAMERA_RETENTION_ROOT")) {
        // Only this package's private managed directory may be swept.
        if (fs::path(archive) != root / "recordings" || parent != archive ||
            run.parent_path() != parent)
            throw std::runtime_error("candidate requires private CAMERA_RETENTION_ROOT");
    }
}

inline void check_profile(const std::map<std::string,std::string>& cfg, const std::string& limit) {
    static const std::pair<const char*,const char*> options[] = {
        {"WIDTH","-w"}, {"HEIGHT","-h"}, {"FPS","--fps"}, {"GOP","--gop"},
        {"PRE_SEC","--pre"}, {"POST_SEC","--post"}, {"RING_MB","--ring-mb"},
        {"KBPS","--kbps"}, {"MAX_EVENT_SEC","--max-event-sec"},
        {"COOLDOWN_SEC","--cooldown"}, {"DISK_MIN_MB","--disk-min-mb"},
        {"DET_SCORE","--det-score"}, {"DET_FRAMES","--det-frames"},
        {"RTSP_PORT","--rtsp"}, {"RTSP_CLIENTS","--rtsp-clients"},
        {"RTSP_DEADLINE","--rtsp-deadline-s"}
    };
    for (auto [name,arg] : options) {
        const auto& value = cfg.at(name);
        if (value.find('\0') != value.npos || !recorder_number(arg, value.c_str()))
            throw std::runtime_error(std::string("invalid ") + name);
    }
    if (!recorder_number("--max-events",limit.c_str()))
        throw std::runtime_error("invalid MAX_EVENTS");
}

inline void check_options(int port, const fs::path& metrics, const fs::path& run, bool production=false) {
    if (!production && port == 8554)
        throw std::runtime_error("production RTSP port reserved");
    if (production && (port!=8554 || !metrics.empty()))
        throw std::runtime_error("production requires 8554 and bounded telemetry");
    if (!metrics.empty() && (metrics.parent_path() != run || metrics.filename().empty() ||
                            metrics.filename() == "." || metrics.filename() == ".."))
        throw std::runtime_error("candidate FRAME_METRICS must be in the new run directory");
}
} // namespace candidate
