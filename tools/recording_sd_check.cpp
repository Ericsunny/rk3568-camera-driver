// Read-only companion to the entrance30 launcher. Never starts the recorder.
#include "../src/storage/target.h"
#include "../src/config/candidate.h"
#include "camera_retention.h"
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

static void require(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

int main(int argc, char **argv) {
    try {
        require((argc == 3 || argc == 4) &&
                (std::string(argv[1]) == "--config" || std::string(argv[1]) == "--probe"),
                "usage: recording_sd_check --config|--probe PACKAGE [EFFECTIVE_UNSET_LIST]");
        const fs::path root(argv[2]);
        require(root.is_absolute() && fs::canonical(root) == root, "expected canonical package");
        const auto dir = root / "recordings";
        std::istringstream unset(argc == 4 ? argv[3] : "");
        for (std::string field; unset >> field;) {
            auto eq = field.find('=');
            auto name = field.substr(0, eq);
            if (name != "CAMERA_SD_UUID" && name != "CAMERA_STORAGE" &&
                name != "CAMERA_RETENTION_ROOT" && name != "CAMERA_MAX_MIB" &&
                name != "CAMERA_TARGET_MIB" && name != "CAMERA_SWEEP_SEC") continue;
            auto value = std::getenv(name.c_str());
            require(!value || (eq != field.npos && field.substr(eq+1) != value),
                    "required setting removed by UnsetEnvironment");
        }
        require(std::getenv("CAMERA_STORAGE") && recording::mode() == recording::Mode::Card,
                "explicit managed SD storage required");
        auto uuid = std::getenv("CAMERA_SD_UUID");
        require(uuid && recording::valid_uuid(uuid), "invalid or missing lowercase SD UUID");
        candidate::check_output(root, dir / "next");
        retention::private_dir(dir);
        const retention::Policy policy;
        std::cout << "storage=sd high_mib=" << policy.high << " low_mib=" << policy.low
                  << " sweep_sec=" << policy.interval << " fallback=none\n";
        if (std::string(argv[1]) == "--config") {
            std::cout << "config=valid mount=unchecked\n";
            return 0;
        }
        auto fd = recording::pin(dir, recording::Mode::Card);
        struct statvfs capacity{};
        struct stat st{};
        require(!fstatvfs(fd.get(), &capacity) && !fstat(fd.get(), &st) &&
                capacity.f_frsize && capacity.f_bavail <= UINT64_MAX / capacity.f_frsize,
                "cannot determine available space");
        auto mib = capacity.f_bavail * uint64_t(capacity.f_frsize) / retention::mib;
        std::cout << "device=" << major(st.st_dev) << ":" << minor(st.st_dev)
                  << " available_mib=" << mib << " minimum_mib=1000\n";
        require(mib >= 1000, "below entrance30 minimum");
        recording::same_directory(fd.get(), dir);
        std::cout << "mount=verified write_test=not_run\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "SD rejected: " << e.what() << '\n';
        return 1;
    }
}
