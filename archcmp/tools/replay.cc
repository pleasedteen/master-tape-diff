// tools/replay.cc -- one round of the demonstration (one process).
//
// Usage: replay round <left> <right> [--verbose]
//
// Opens both reels, runs the whole-reel query and the selection query,
// checks that the selection result equals the whole result intersected with
// the selection, and prints one machine-readable line with the process peak
// RSS.  demo/run_replay.sh runs this twice (intact pair, then the pair with
// the per-sample segment damaged) and enforces the 48 MiB budget.
#include "archcmp/types.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

using namespace archcmp;

namespace {

constexpr u64 kMi = 1u << 20;
constexpr u64 kSelBegin = 5 * kMi;
constexpr u64 kSelEnd = 13 * kMi;

u64 peak_rss_kb() {
    struct rusage ru {};
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return u64(ru.ru_maxrss);
}

struct Query {
    std::vector<DiffRange> ranges;
    Status status = Status::Ok;
    std::string error;
};

Query run_query(const Reel& l, const Reel& r, u64 begin, u64 end) {
    Query q;
    ReelError err;
    Status st = compare_range(l, r, begin, end,
                              [&](const DiffRange& d) {
                                  q.ranges.push_back(d);
                                  return true;
                              },
                              &err);
    q.status = st;
    if (st != Status::Ok) q.error = err.message;
    return q;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4 || std::strcmp(argv[1], "round") != 0) {
        std::fprintf(stderr, "usage: %s round <left> <right> [--verbose]\n", argv[0]);
        return 2;
    }
    const char* lpath = argv[2];
    const char* rpath = argv[3];
    bool verbose = argc > 4 && std::strcmp(argv[4], "--verbose") == 0;

    Reel left, right;
    std::string err;
    if (left.open(lpath, &err) != Status::Ok) {
        std::fprintf(stderr, "left reel: %s\n", err.c_str());
        return 1;
    }
    if (right.open(rpath, &err) != Status::Ok) {
        std::fprintf(stderr, "right reel: %s\n", err.c_str());
        return 1;
    }

    if (verbose) {
        std::fprintf(stderr, "left  %llu samples, %zu segments:",
                     (unsigned long long)left.info().total_samples,
                     left.info().segments.size());
        for (size_t i = 0; i < left.info().segments.size(); ++i)
            std::fprintf(stderr, " %s%s", left.info().segments[i].id_display.c_str(),
                         left.segment_readable(i) ? "" : "(BAD)");
        std::fprintf(stderr, "\nright %llu samples, %zu segments:",
                     (unsigned long long)right.info().total_samples,
                     right.info().segments.size());
        for (size_t i = 0; i < right.info().segments.size(); ++i)
            std::fprintf(stderr, " %s%s", right.info().segments[i].id_display.c_str(),
                         right.segment_readable(i) ? "" : "(BAD)");
        std::fprintf(stderr, "\n");
    }

    u64 common = std::min(left.info().total_samples, right.info().total_samples);
    Query whole = run_query(left, right, 0, common);
    Query sel = run_query(left, right, kSelBegin, kSelEnd);

    // Selection must equal whole ∩ selection.
    bool intersection_ok = whole.status == Status::Ok && sel.status == Status::Ok;
    if (intersection_ok) {
        std::vector<DiffRange> expect;
        for (const DiffRange& d : whole.ranges) {
            u64 b = std::max(d.begin, kSelBegin), e = std::min(d.end, kSelEnd);
            if (b < e) expect.push_back(DiffRange{d.kind, b, e});
        }
        if (expect.size() != sel.ranges.size()) {
            intersection_ok = false;
        } else {
            for (size_t i = 0; i < sel.ranges.size(); ++i) {
                if (sel.ranges[i].kind != expect[i].kind || sel.ranges[i].begin != expect[i].begin ||
                    sel.ranges[i].end != expect[i].end) {
                    intersection_ok = false;
                    break;
                }
            }
        }
    }

    if (verbose) {
        std::fprintf(stderr, "whole-reel result (%zu ranges):\n", whole.ranges.size());
        for (const DiffRange& d : whole.ranges)
            std::fprintf(stderr, "  %-22s [%llu,%llu) %llu samples\n", diff_kind_name(d.kind),
                         (unsigned long long)d.begin, (unsigned long long)d.end,
                         (unsigned long long)(d.end - d.begin));
        std::fprintf(stderr, "selection [%llu,%llu) result (%zu ranges):\n",
                     (unsigned long long)kSelBegin, (unsigned long long)kSelEnd,
                     sel.ranges.size());
        for (const DiffRange& d : sel.ranges)
            std::fprintf(stderr, "  %-22s [%llu,%llu) %llu samples\n", diff_kind_name(d.kind),
                         (unsigned long long)d.begin, (unsigned long long)d.end,
                         (unsigned long long)(d.end - d.begin));
    }

    u64 peak = peak_rss_kb();
    std::printf("ROUND whole_ranges=%zu sel_ranges=%zu peak_rss_kb=%llu whole_ok=%d sel_ok=%d "
                "intersection_ok=%d\n",
                whole.ranges.size(), sel.ranges.size(), (unsigned long long)peak,
                whole.status == Status::Ok ? 1 : 0, sel.status == Status::Ok ? 1 : 0,
                intersection_ok ? 1 : 0);
    if (whole.status != Status::Ok || sel.status != Status::Ok) {
        std::fprintf(stderr, "compare error: %s\n",
                     whole.status != Status::Ok ? whole.error.c_str() : sel.error.c_str());
        return 1;
    }
    return intersection_ok ? 0 : 1;
}
