// Linux host test. Execute the real launcher and supervisor. No ISP or shell.
#include "camera_process.h"
#include "../../src/storage/target.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;
using Args = std::vector<std::string>;

static void check(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}
static std::string read(const fs::path& p) {
    std::ifstream in(p);
    check(in.good(), "cannot read " + p.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

static int substitute(const std::string& name, const Args& args) {
    if (name == "pgrep") std::cout << "123\n";
    else if (name == "fuser") return 1;
    else if (name == "resolve_camera") std::cout << (args.size() == 3 ? "/dev/zero" : "/dev/null");
    else if (name == "evrec") {
        if (args.size() == 2 && args[1] == "--help") {
            std::cout << "--encoder-input --npu-input --frame-metrics --detect-selfpath "
                         "--selfpath-contiguous --selfpath-poll\n";
            if (!getenv("TEST_LEGACY_EVREC")) std::cout << "--selfpath-policy\n";
        } else {
            std::ofstream out(fs::canonical("/proc/self/exe").parent_path() / "received");
            for (auto& s : args) out << s << '\n';
            return out.good() ? 0 : 1;
        }
    } else if (name != "ss" && name != "camera_retention") return 2;
    return 0;
}

static void exercise(const fs::path& root) {
    auto bin = fs::canonical("/proc/self/exe").parent_path();
    for (auto name : {"camera_demo", "camera_service"})
        fs::copy_file(bin / name, root / name);
    for (auto name : {"evrec", "resolve_camera", "camera_delivery", "camera_retention",
                      "pgrep", "fuser", "ss", "ffmpeg", "ffprobe"})
        fs::copy_file("/proc/self/exe", root / name);
    fs::copy("config", root / "config", fs::copy_options::recursive);
    std::ofstream(root / "model") << "abc";
    for (auto profile: {"imx415-isp.env","imx415-isp-30.env"})
        std::ofstream(root / "config" / profile, std::ios::app)
        << "\nMODEL=" << (root / "model").string()
        << "\nMODEL_SHA256=ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n";
    check(clearenv() == 0, "clearenv");
    setenv("PATH", (root.string() + ":/usr/bin:/bin").c_str(), 1);
    auto launch = [&](const std::string& mode, const fs::path& run) {
        return camera::run({(root / "camera_demo").string(), "imx415-isp", mode, run.string()}, 10);
    };
    for (std::string mode : {"manual", "detect", "entrance"}) {
        auto run = root / mode;
        if (mode == "detect") setenv("RTSP_PORT_OVERRIDE", "18597", 1);
        setenv("FRAME_METRICS", (run / "frames.csv").c_str(), 1);
        auto r = launch(mode, run);
        check(r.status == 0, mode + ": " + r.err);
        auto actual = read(root / "received");
        check(actual == read(run / "argv.txt"), "recorded argv differs from exec");
        check(actual.rfind((root / "evrec").string() + "\n", 0) == 0, "wrong evrec");
        auto has = [&](const std::string& s) { return actual.find("\n" + s + "\n") != actual.npos; };
        check(has("-d\n/dev/null") && has("--fps\n30") && has("--gop\n15") &&
              has("--recover\n1") && has("--frame-metrics\n" + (run / "frames.csv").string()) &&
              has("--rtsp\n" + std::string(mode == "detect" ? "18597" : "18596")), "profile");
        check(has("--detect") == (mode != "manual") && has("--trigger") == (mode == "manual") &&
              has("--detect-selfpath\n/dev/zero") == (mode == "entrance") &&
              has("--selfpath-poll") == (mode == "entrance") &&
              has("--selfpath-contiguous") == (mode == "entrance"), "mode mismatch");
        check(has("--selfpath-policy") == (mode == "entrance") &&
              has("--selfpath-policy\nlatest15") == (mode == "entrance"), "wrong sampling default");
        unsetenv("RTSP_PORT_OVERRIDE");
        unsetenv("FRAME_METRICS");
        std::cout << "PASS " << mode << " argv and siblings\n";
    }
    setenv("CAMERA_SOURCE_FPS","15",1);
    check(launch("entrance30",root/"wrong-clock").status!=0,"15 Hz entrance30 accepted");
    auto slow=launch("entrance", root/"slow");
    check(!slow.status && read(root/"received").find("--fps\n15\n")!=std::string::npos &&
          read(root/"received").find("--selfpath-policy\nlatest\n")!=std::string::npos,"15 Hz profile");
    unsetenv("CAMERA_SOURCE_FPS");
    check(!launch("entrance30",root/"slot").status &&
          read(root/"received").find("--selfpath-policy\nlatest15\n")!=std::string::npos,
          "entrance30 alias");
    setenv("CAMERA_DEPLOYMENT","entrance30",1);
    check(launch("entrance30",root/"no-archive").status!=0,"unmanaged deployment");
    unsetenv("CAMERA_DEPLOYMENT");
    setenv("RTSP_PORT_OVERRIDE","8554",1);
    check(launch("entrance30",root/"reserved").status!=0,"test on production port");
    unsetenv("RTSP_PORT_OVERRIDE");
    std::cout<<"PASS entrance30 alias, wrong FPS, unregistered archive and reserved port\n";
    std::cout<<"PASS 30 Hz default, 15 Hz actual source selects all latest frames\n";
    setenv("TEST_LEGACY_EVREC", "1", 1);
    auto legacy = launch("entrance", root / "legacy");
    unsetenv("TEST_LEGACY_EVREC");
    check(legacy.status == 1 && legacy.err.find("--selfpath-policy") != legacy.err.npos &&
          !fs::exists(root / "legacy"), "incompatible evrec accepted");
    std::cout << "PASS latest15 default only for entrance and reject incompatible evrec\n";
    for (const char *policy:{"fifo","latest15","latest","deadline100"}) {
        setenv("SELFPATH_POLICY",policy,1);
        auto run=root/policy;
        auto result=launch("entrance",run);
        check(!result.status && read(root/"received")==read(run/"argv.txt") &&
              read(run/"argv.txt").find(std::string("--selfpath-policy\n")+policy+"\n")!=std::string::npos,
              "sampling policy missing: "+result.err);
    }
    unsetenv("SELFPATH_POLICY");
    std::cout<<"PASS four sampling policies recorded in argv\n";
    auto reject = [&](const char *key, const char *value, const char *reason) {
        setenv(key, value, 1);
        auto r = launch("manual", root / "forbidden");
        unsetenv(key);
        check(r.status == 1 && r.err.find(reason) != r.err.npos && !fs::exists(root / "forbidden"),
              std::string(key) + ": " + r.err);
        std::cout << "PASS reject " << key << '\n';
    };
    reject("CAMERA_ROOT", "/", "CAMERA_ROOT");
    reject("SELFPATH_POLICY", "typo", "SELFPATH_POLICY");
    reject("EVREC_BIN", "/bin/true", "EVREC_BIN");
    reject("RTSP_PORT_OVERRIDE", "08554", "port reserved");
    reject("CAMERA_RETENTION_ROOT", "/var/lib/entrance-events", "CAMERA_RETENTION_ROOT");
    reject("FRAME_METRICS", "/tmp/unrelated.csv", "FRAME_METRICS");
    reject("MAX_EVENTS", "2147483648", "MAX_EVENTS");
    reject("MAX_EVENTS", "3events", "MAX_EVENTS");
    reject("CAMERA_SOURCE_FPS","25","CAMERA_SOURCE_FPS");
    reject("CAMERA_STORAGE","sd","CAMERA_RETENTION_ROOT");
    reject("CAMERA_STORAGE","typo","CAMERA_STORAGE");
    reject("CAMERA_SD_UUID","../../bad","CAMERA_SD_UUID");
    auto profile = root / "config/imx415-isp-30.env";
    auto original = read(profile);
    for (auto invalid : {"DET_SCORE=NaN", "DET_SCORE=inf", "KBPS=126323", "FPS=15x", "RING_MB=-1"}) {
        std::ofstream(profile) << original << "\n" << invalid << "\n";
        auto bad = launch("manual",root / "invalid");
        check(bad.status == 1 && bad.err.find("invalid ") != bad.err.npos &&
              !fs::exists(root / "invalid"), invalid);
    }
    std::ofstream(profile) << original;
    auto parent = root / std::string(190,'a') / std::string(190,'b');
    fs::create_directories(parent);
    for (size_t length : {486,489}) {
        auto path = parent / std::string(length - parent.string().size() - 1, 'x');
        auto bad = launch("manual",path);
        check(path.string().size()==length && bad.status==1 &&
              bad.err.find("too long event path")!=bad.err.npos && !fs::exists(path), "length");
    }
    check(!launch("manual",root / "门口 \"一号\"").status, "UTF-8 and quotes");
    std::cout << "PASS strict profile, 486/489 rejected before mkdir, UTF-8 quotes accepted\n";
    fs::create_directory(root / "recordings");
    fs::permissions(root / "recordings", fs::perms::owner_all);
    // Check the shipped unit itself. An absolute archive from an older release
    // passes systemd-analyze but is rejected by the launcher's ownership check.
    const auto unit=read("deploy/entrance30/91-s21.conf");
    const std::string package="/opt/entrance/releases/s21";
    const auto archive=package+"/recordings";
    check(unit.find("WorkingDirectory="+package+"\n")!=unit.npos &&
          unit.find("Environment=CAMERA_RETENTION_ROOT="+archive+"\n")!=unit.npos &&
          unit.find("ExecStart="+package+"/camera_demo imx415-isp entrance30 "+archive+"/next\n")!=unit.npos,
          "unit mixes release and archive paths");
    fs::create_directories(root/"old/recordings");
    setenv("CAMERA_RETENTION_ROOT",(root/"old/recordings").c_str(),1);
    auto cross=launch("entrance30",root/"old/recordings/next");
    check(cross.status && cross.err.find("requires private CAMERA_RETENTION_ROOT")!=cross.err.npos &&
          fs::is_empty(root/"old/recordings"),"cross-release cleanup allowed");
    std::cout<<"PASS S21 unit uses private archive, cross-release retention blocked\n";
    setenv("CAMERA_RETENTION_ROOT", (root / "recordings").c_str(), 1);
    auto missing=launch("manual",root/"recordings/next");
    check(missing.status && fs::is_empty(root/"recordings"),"missing UUID wrote files");
    setenv("CAMERA_SD_UUID","01234567-89ab-0123-4567-0123456789ab",1);
    auto wrong=launch("manual",root/"recordings/next");
    check(wrong.status && fs::is_empty(root/"recordings"),"unmounted root accepted");
    unsetenv("CAMERA_SD_UUID");
    setenv("CAMERA_STORAGE","local",1);
    setenv("CAMERA_DEPLOYMENT","entrance30",1);
    check(launch("entrance30",root/"recordings/next").status!=0,"local production bypass");
    unsetenv("CAMERA_DEPLOYMENT");
    auto managed = launch("manual", root / "recordings/next");
    check(!managed.status && fs::exists(root / "recordings/run-00000001/.camera-retention-v1"),
          "managed run: " + managed.err);
    unsetenv("CAMERA_RETENTION_ROOT");
    unsetenv("CAMERA_STORAGE");
    check(launch("manual",root/"recordings/unmanaged").status!=0,"bypass with unset root");
    recording::Card card{9,8,8,9,EXT4_SUPER_MAGIC,true,"SD"};
    check(card.matches(),"valid card");
    auto bad=card; bad.writable=false; check(!bad.matches(),"read-only");
    bad=card; bad.medium="MMC"; check(!bad.matches(),"eMMC");
    bad=card; bad.expected=7; check(!bad.matches(),"wrong UUID");
    bad=card; bad.parent=9; check(!bad.matches(),"not a mount");
    bad=card; bad.system=9; check(!bad.matches(),"root device");
    bad=card; bad.type=TMPFS_MAGIC; check(!bad.matches(),"incorrect filesystem");
    check(!recording::valid_uuid("../wrong"),"unsafe UUID");
    char memory[]="/dev/shm/entrance-once-XXXXXX";
    check(mkdtemp(memory),"tmpfs sandbox");
    setenv("CAMERA_STORAGE","once",1);
    setenv("MAX_EVENTS","0",1);
    check(launch("manual",fs::path(memory)/"invalid").status!=0,"unbounded once");
    unsetenv("MAX_EVENTS");
    auto once=launch("manual",fs::path(memory)/"check");
    auto args=read(root/"received");
    check(!once.status && args.find("--max-events\n1\n")!=args.npos &&
          args.find("--disk-min-mb\n256\n")!=args.npos &&
          args.find("--rtp-trace\n")!=args.npos,"once: "+once.err);
    unsetenv("CAMERA_STORAGE");
    fs::remove_all(memory);
    std::cout<<"PASS SD missing/wrong/readonly/root, tmpfs one-event limit\n";
    fs::remove(root / "camera_delivery");
    fs::create_symlink("/bin/true", root / "camera_delivery");
    auto r = launch("manual", root / "redirect");
    check(r.status == 1 && r.err.find("redirected") != r.err.npos &&
          !fs::exists(root / "redirect"), "redirected helper");
    std::cout << "PASS private retention and redirected helper rejection\n";
}

int main(int argc, char **argv) {
    auto name = fs::path(argv[0]).filename().string();
    if (name != "test_launcher") return substitute(name, Args(argv, argv + argc));
    char folder[] = "/tmp/entrance-host-XXXXXX";
    if (!mkdtemp(folder)) return 1;
    try {
        exercise(folder);
        fs::remove_all(folder);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL in " << folder << ": " << e.what() << '\n';
        return 1;
    }
}
