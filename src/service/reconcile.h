#pragma once
#include <filesystem>
#include <string>
long frame_count(const std::string&, const std::filesystem::path&);
long packet_frames(const std::filesystem::path&, long long, double, double);
struct PacketSpan {
    long frames{};
    double first{}, last{};
};
PacketSpan inspect_packets(const std::filesystem::path&,long long);
int delivery_main(int argc, char **argv);
