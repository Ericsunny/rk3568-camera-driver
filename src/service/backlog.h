#pragma once
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
namespace service {
constexpr unsigned capacity=32;
struct Job {
    std::string key;
    unsigned tries=0;
    uint64_t due=0;
};
// One bounded reply per isolated directory scan. Key is a controlled event
// stem for a private run, or run-NNNNNNNN/stem under a managed archive.
struct Batch {
    uint64_t bytes=0, oldest_seconds=0, pending=0, conflicts=0;
    unsigned count=0, more=0, orphan=0;
    // Observations only. Never affect admission, retry or the public wire format.
    uint64_t invalid_receipts=0, invalid_media=0, failed_receipts=0, holds=0;
    uint64_t orphan_bytes=0, orphan_oldest=0;
    char keys[capacity][192]{};
};
Batch scan(const std::filesystem::path& root, const std::filesystem::path& live,
           bool managed, const std::deque<Job>& active, const std::string& cursor,
           bool final, bool audit=true);
}
