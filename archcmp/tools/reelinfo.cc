// tools/reelinfo.cc -- inspect a reel: header, directory, segment verdicts.
//
// Usage: reelinfo <reel> [--verify]
//   --verify re-decodes every readable segment and re-checks its sound CRC.
#include "archcmp/types.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace archcmp;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <reel> [--verify]\n", argv[0]);
        return 2;
    }
    bool verify = argc > 2 && std::strcmp(argv[2], "--verify") == 0;
    Reel reel;
    std::string err;
    Status st = reel.open(argv[1], &err);
    if (st != Status::Ok) {
        std::fprintf(stderr, "open failed: %s (%s)\n", status_name(st), err.c_str());
        return 1;
    }
    const ReelInfo& info = reel.info();
    std::printf("file      : %s\n", reel.path().c_str());
    std::printf("format    : %s\n", reel.is_archive() ? "ARCM split-file archive directory"
                                                      : "ACR1 single reel");
    std::printf("bytes     : %llu\n", (unsigned long long)info.file_bytes);
    std::printf("rate      : %u Hz, mono %u-bit\n", info.sample_rate_hz, unsigned(info.bits_per_sample));
    std::printf("samples   : %llu\n", (unsigned long long)info.total_samples);
    std::printf("data area : offset %llu, %llu bytes\n",
                (unsigned long long)info.data_offset, (unsigned long long)info.data_bytes);
    std::printf("segments  : %zu\n", info.segments.size());
    int bad = 0;
    for (size_t i = 0; i < info.segments.size(); ++i) {
        const Segment& s = info.segments[i];
        bool ok = reel.segment_readable(i);
        if (reel.is_archive()) {
            std::printf("  [%zu] %-16s timeline [%llu,%llu) samples %llu  piece %-16s %s%s\n",
                        i, s.id_display.c_str(),
                        (unsigned long long)s.timeline_start,
                        (unsigned long long)s.timeline_end(),
                        (unsigned long long)s.sample_count,
                        reel.segment_piece_name(i).c_str(),
                        ok ? "readable" : "UNREADABLE",
                        reel.segment_recovered(i) ? " (recovered via parity)" : "");
        } else {
            std::printf("  [%zu] %-16s timeline [%llu,%llu) samples %llu  file [%llu,+%llu)  %s\n",
                        i, s.id_display.c_str(),
                        (unsigned long long)s.timeline_start,
                        (unsigned long long)s.timeline_end(),
                        (unsigned long long)s.sample_count,
                        (unsigned long long)s.file_offset,
                        (unsigned long long)s.file_bytes,
                        ok ? "readable" : "UNREADABLE");
        }
        if (!ok) {
            std::printf("        reason: %s\n", reel.segment_problem(i).c_str());
            ++bad;
        } else if (verify) {
            std::string verr;
            if (verify_segment(reel, i, &verr) != Status::Ok) {
                std::printf("        verify failed: %s\n", verr.c_str());
                ++bad;
            } else {
                std::printf("        verified: sound CRC %08x matches after full decode\n",
                            unsigned(s.sound_crc32));
            }
        }
    }
    std::printf("verdict   : %zu readable, %d bad\n", info.segments.size() - size_t(bad), bad);
    return 0;
}
