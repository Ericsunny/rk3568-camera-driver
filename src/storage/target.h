#pragma once
#include "../resource/unique.h"
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>

namespace recording {
namespace fs = std::filesystem;
enum class Mode { Directory, Once, Card, Emmc };
inline Mode mode() {
    auto raw = std::getenv("CAMERA_STORAGE");
    const bool managed = std::getenv("CAMERA_RETENTION_ROOT") != nullptr;
    std::string name = raw ? raw : (managed ? "sd" : "local");
    if (name == "sd") {
        if (!managed) throw std::runtime_error("sd requires CAMERA_RETENTION_ROOT");
        return Mode::Card;
    }
    if (std::getenv("CAMERA_SD_UUID"))
        throw std::runtime_error("CAMERA_SD_UUID requires sd storage");
    if (name == "emmc" && managed) return Mode::Emmc;
    if (name == "local") return Mode::Directory;
    if (name == "once" && !managed) return Mode::Once;
    throw std::runtime_error("invalid CAMERA_STORAGE or retention root");
}

inline bool valid_uuid(const std::string& id) {
    if (id.size() != 36) return false;
    for (size_t i=0; i<id.size(); ++i) {
        const bool dash = i==8 || i==13 || i==18 || i==23;
        if (dash ? id[i]!='-' : !std::strchr("0123456789abcdef",id[i])) return false;
    }
    return true;
}

struct Card {
    dev_t mounted, parent, system, expected;
    long type;
    bool writable;
    std::string medium;
    bool matches() const {
        return mounted != parent && mounted != system && mounted == expected &&
               type == EXT4_SUPER_MAGIC && writable && medium == "SD";
    }
};

inline void verify_card(int fd) {
    auto uuid = std::getenv("CAMERA_SD_UUID");
    if (!uuid || !valid_uuid(uuid))
        throw std::runtime_error("expected lowercase ext4 CAMERA_SD_UUID");
    struct stat mount{}, parent{}, system{}, expected{};
    struct statfs kind{};
    struct statvfs flags{};
    if (fstat(fd,&mount) || fstatat(fd,"..",&parent,0) || stat("/",&system) ||
        fstatfs(fd,&kind) || fstatvfs(fd,&flags) ||
        stat((fs::path("/dev/disk/by-uuid")/uuid).c_str(),&expected) ||
        !S_ISBLK(expected.st_mode))
        throw std::runtime_error("SD mount or configured UUID unavailable");
    const auto number = std::to_string(major(mount.st_dev))+":"+std::to_string(minor(mount.st_dev));
    auto block = fs::canonical(fs::path("/sys/dev/block")/number);
    if (fs::exists(block/"partition")) block = block.parent_path();
    std::string medium;
    std::ifstream(block/"device/type") >> medium;
    Card info{mount.st_dev,parent.st_dev,system.st_dev,expected.st_rdev,
              static_cast<long>(kind.f_type),!(flags.f_flag&ST_RDONLY),medium};
    if (!info.matches())
        throw std::runtime_error("expected a separate writable ext4 SD mount matching UUID");
}

// Explicit #68 deployment only. An absent SD card never selects eMMC.
inline void verify_emmc(int fd) {
    struct stat dir{}, system{};
    struct statfs kind{};
    struct statvfs flags{};
    if (fstat(fd,&dir) || stat("/",&system) || dir.st_dev!=system.st_dev ||
        fstatfs(fd,&kind) || kind.f_type!=EXT4_SUPER_MAGIC ||
        fstatvfs(fd,&flags) || (flags.f_flag&ST_RDONLY) ||
        dir.st_uid!=geteuid() || (dir.st_mode&0077))
        throw std::runtime_error("expected private directory on writable ext4 system eMMC");
    auto dev=std::to_string(major(dir.st_dev))+":"+std::to_string(minor(dir.st_dev));
    auto block=fs::canonical(fs::path("/sys/dev/block")/dev);
    if (fs::exists(block/"partition")) block=block.parent_path();
    std::string medium,removable;
    std::ifstream(block/"device/type")>>medium;
    std::ifstream(block/"removable")>>removable;
    if (medium!="MMC" || removable!="0")
        throw std::runtime_error("system volume is not fixed MMC");
}

// Hold this descriptor across enumeration and mkdirat. If the mount disappears
// under the path, creation cannot fall through to a directory on the root FS.
inline camera::UniqueFd pin(const fs::path& parent,Mode choice) {
    if (fs::canonical(parent)!=parent) throw std::runtime_error("non-canonical output parent");
    camera::UniqueFd fd(open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
    if (fd.get()<0) throw std::runtime_error("cannot pin output parent");
    if (choice==Mode::Card) verify_card(fd.get());
    if (choice==Mode::Emmc) verify_emmc(fd.get());
    if (choice==Mode::Once) {
        struct statfs kind{};
        if (fstatfs(fd.get(),&kind) || kind.f_type!=TMPFS_MAGIC)
            throw std::runtime_error("once requires tmpfs");
    }
    return fd;
}

inline void same_directory(int fd,const fs::path& path) {
    struct stat held{}, live{};
    if (fstat(fd,&held) || lstat(path.c_str(),&live) || !S_ISDIR(live.st_mode) ||
        held.st_dev!=live.st_dev || held.st_ino!=live.st_ino)
        throw std::runtime_error("recording directory changed");
}
} // namespace recording
