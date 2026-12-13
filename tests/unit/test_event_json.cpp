#include "camera_json.h"
#include "camera_process.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs=std::filesystem;
static std::string read(const fs::path& path)
{
    std::ifstream file(path);
    assert(file.good());
    return {std::istreambuf_iterator<char>(file), {}};
}

int main(int argc,char **argv)
{
    char folder[]="/tmp/entrance-\"门口\"-\\-XXXXXX";
    assert(mkdtemp(folder));
    fs::path dir=folder;
    std::ofstream(dir/"event-03.part")<<"existing contents";
    std::vector<std::string> args={"build/host-next/test_event_output",folder};
    if (argc==2) args.push_back(argv[1]);
    auto result=camera::run(args,10);
    std::cout << result.out;
    std::cerr << result.err;
    assert(!result.status);
    for (std::string base : {"event-01","event-01-s1"}) {
        auto data=camera::parse_json(read(dir/(base+".json")));
        assert(data.at("schema").number()==2 && data.at("bytes").number()==12);
        assert(data.at("file").text==(dir/(base+".h264")).string());
        assert(data.at("close_reason").text==(base=="event-01"?"trigger\"\\\t\n":"segment"));
        assert(read(dir/(base+".h264"))=="DATADATADATA");
        assert(fs::file_size(dir/(base+".packets.csv"))>70);
    }
    assert(read(dir/"event-02.json")=="keep" && fs::exists(dir/"event-02.pending.json"));
    assert(read(dir/"event-03.part")=="existing contents");
    for (std::string base : {"event-04","event-04-s1"}) {
        const bool first=base=="event-04";
        auto path=dir/(base+".json");
        auto data=camera::parse_json(read(path));
        assert(data.at("event_id").number()==4 && data.at("segment_index").number()==!first);
        assert(data.at("trigger_seq").number()==45 && data.at("coalesced").number()==1);
        assert(data.at("close_reason").text==(first?"max_duration":"target_left"));
        std::ifstream csv(dir/(base+".packets.csv"));
        std::string row;
        assert(std::getline(csv,row));
        unsigned seq=first?0:60;
        while (std::getline(csv,row)) assert(std::stoul(row)==seq++);
        assert(seq==(first?61:92));
        if (argc==2) {
            auto receipt=camera::run({"build/host-next/camera_delivery",path.string()},30);
            std::cerr << receipt.err << receipt.out;
            assert(!receipt.status);
            auto report=camera::parse_json(read(dir/(base+".delivery.json")));
            assert(report.at("status").text=="complete" && report.at("video_frames").number()==(first?61:32));
            std::cout<<"PASS "<<base<<" frames="<<report.at("video_frames").number()<<" complete\n";
            if (first) {
                char scratch[]="/dev/shm/media-test-XXXXXX";
                assert(mkdtemp(scratch));
                fs::path out=scratch, history=dir/"history";
                fs::create_directory(history);
                auto source=history/(base+".h264"), packets=history/(base+".packets.csv");
                fs::copy_file(dir/source.filename(),source);
                const auto original=read(source);
                const auto rows=read(dir/packets.filename());
                std::ofstream(packets)<<rows<<"invalid\n";
                fs::permissions(packets,fs::perms::owner_read|fs::perms::owner_write);
                std::vector<std::string> recover={"build/host-next/camera_delivery","--salvage",source.string(),scratch};
                auto invalid=camera::run(recover,30);
                assert(invalid.status && invalid.err.find("invalid packet log")!=std::string::npos && fs::is_empty(out));
                std::ofstream(packets)<<rows;
                auto copy=camera::run(recover,30);
                std::cerr<<copy.err<<copy.out;
                assert(!copy.status);
                auto media=camera::parse_json(read(out/"history-event-04.salvage.json"));
                assert(media.at("status").text=="media_only" && media.at("frames").number()==61);
                auto video=out/"history-event-04.salvaged.mp4";
                const auto saved=read(video);
                assert(!saved.empty() && camera::run(recover,30).status && saved==read(video));
                assert(read(source)==original && read(packets)==rows);
                assert(std::distance(fs::directory_iterator(history),fs::directory_iterator())==2);
                fs::remove_all(out);
                std::cout<<"PASS media-only salvage, bad packets rejected, immutable source and copy\n";
            }
        }
    }
    std::cout<<"PASS source 0..60 then 60..91, overlap exactly once, original trigger retained\n";
    std::cout<<"PASS schema 2 path/reason round trip, two segments, existing .part and racing .json untouched\n";
    fs::remove_all(dir);
}
