// tools/reelcmp.cc -- compare two reels over a selection.
//
// Usage: reelcmp <left> <right> [--begin N] [--end N] [--quiet]
//
// Prints merged result ranges in sample order, one per line:
//   <kind> <begin> <end> <samples>
// Identical stretches are skipped.  A selection is intersected with the
// whole-reel result: the output for [b,e) is exactly the whole-reel output
// clipped to [b,e), because comparison is position-wise.
#include "archcmp/types.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace archcmp;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <left> <right> [--begin N] [--end N] [--quiet]\n", argv[0]);
        return 2;
    }
    u64 begin = 0, end = ~u64(0);
    bool quiet = false;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--begin") && i + 1 < argc) begin = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--end") && i + 1 < argc) end = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--quiet")) quiet = true;
        else { std::fprintf(stderr, "bad arg %s\n", argv[i]); return 2; }
    }

    Reel left, right;
    std::string err;
    Status st = left.open(argv[1], &err);
    if (st != Status::Ok) { std::fprintf(stderr, "left: %s\n", err.c_str()); return 1; }
    st = right.open(argv[2], &err);
    if (st != Status::Ok) { std::fprintf(stderr, "right: %s\n", err.c_str()); return 1; }

    u64 common = std::min(left.info().total_samples, right.info().total_samples);
    if (end > common) end = common;
    if (begin > end) begin = end;
    if (!quiet) {
        std::fprintf(stderr,
                     "left  %llu samples, %zu segments | right %llu samples, %zu segments\n"
                     "query [%llu,%llu) of common %llu\n",
                     (unsigned long long)left.info().total_samples, left.info().segments.size(),
                     (unsigned long long)right.info().total_samples, right.info().segments.size(),
                     (unsigned long long)begin, (unsigned long long)end,
                     (unsigned long long)common);
    }

    ReelError rerr;
    u64 n = 0;
    st = compare_range(left, right, begin, end,
                       [&](const DiffRange& r) {
                           std::printf("%s %llu %llu %llu\n", diff_kind_name(r.kind),
                                       (unsigned long long)r.begin,
                                       (unsigned long long)r.end,
                                       (unsigned long long)(r.end - r.begin));
                           ++n;
                           return true;
                       },
                       &rerr);
    if (st != Status::Ok) {
        std::fprintf(stderr, "compare failed: %s (%s)\n", status_name(st), rerr.message.c_str());
        return 1;
    }
    if (!quiet) std::fprintf(stderr, "%llu result ranges\n", (unsigned long long)n);
    return n ? 0 : 0;
}
