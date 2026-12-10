// tools/reellong.cc -- one round of the 128 Gi-sample demonstration.
//
// Usage: reellong round <left> <right> [--gen DIR] [--damaged] [--verbose]
//
// With --gen it first (re)builds the pair into DIR (single process).  Then,
// still in this process, it opens both reels, runs the whole-reel query and
// the selection query, checks both against the deterministic reference, checks
// that selection == whole ∩ selection, and prints one machine-readable line
// with the round's wall time and peak resident set.
//
// Exit status is non-zero on any mismatch, on a wrong readability verdict, or
// when the round exceeds its 4 s limit.
#include "archcmp/types.h"
#include "archcmp/long_scenario.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sys/resource.h>
#include <vector>

using namespace archcmp;
using namespace archcmp::lng;

namespace {

u64 peak_rss_kb() {
    struct rusage ru {};
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return u64(ru.ru_maxrss);
}

const char* kind_tag(DiffKind k) {
    switch (k) {
    case DiffKind::Different: return "different";
    case DiffKind::OnlyLeftUnreadable: return "only-left-unreadable";
    case DiffKind::OnlyRightUnreadable: return "only-right-unreadable";
    case DiffKind::BothUnreadable: return "both-unreadable";
    case DiffKind::Same: return "same";
    }
    return "?";
}

bool same_ranges(const std::vector<DiffRange>& got, const std::vector<DiffRange>& want) {
    if (got.size() != want.size()) return false;
    for (size_t i = 0; i < got.size(); ++i)
        if (got[i].kind != want[i].kind || got[i].begin != want[i].begin ||
            got[i].end != want[i].end)
            return false;
    return true;
}

void print_ranges(const char* label, const std::vector<DiffRange>& v) {
    std::fprintf(stderr, "%s (%zu ranges):\n", label, v.size());
    for (const DiffRange& d : v)
        std::fprintf(stderr, "  %-22s [%llu,%llu) %llu samples\n", kind_tag(d.kind),
                     (unsigned long long)d.begin, (unsigned long long)d.end,
                     (unsigned long long)(d.end - d.begin));
}

struct Query {
    std::vector<DiffRange> ranges;
    Status status = Status::Ok;
    std::string error;
};

Query run_query(const Reel& l, const Reel& r, u64 begin, u64 end) {
    Query q;
    ReelError err;
    q.status = compare_range(l, r, begin, end,
                             [&](const DiffRange& d) {
                                 q.ranges.push_back(d);
                                 return true;
                              },
                             &err);
    if (q.status != Status::Ok) q.error = err.message;
    return q;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4 || std::strcmp(argv[1], "round") != 0) {
        std::fprintf(stderr,
                     "usage: %s round <left> <right> [--gen DIR] [--damaged] [--verbose]\n",
                     argv[0]);
        return 2;
    }
    const char* lpath = argv[2];
    const char* rpath = argv[3];
    std::string gen_dir, gen_l, gen_r;
    bool damaged = false, verbose = false;
    for (int i = 4; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--gen") && i + 1 < argc) gen_dir = argv[++i];
        else if (!std::strcmp(argv[i], "--damaged")) damaged = true;
        else if (!std::strcmp(argv[i], "--verbose")) verbose = true;
        else { std::fprintf(stderr, "bad arg %s\n", argv[i]); return 2; }
    }

    auto round_start = std::chrono::steady_clock::now();
    int fail = 0;

    if (!gen_dir.empty()) {
        std::string err;
        if (build_long_reels(gen_dir, damaged, &err) != Status::Ok) {
            std::fprintf(stderr, "build failed: %s\n", err.c_str());
            return 1;
        }
        // The damaged round writes the same file names, so re-open from DIR.
        gen_l = gen_dir + "/long_L.acr";
        gen_r = gen_dir + "/long_R.acr";
        lpath = gen_l.c_str();
        rpath = gen_r.c_str();
    }

    Reel left, right;
    std::string err;
    if (left.open(lpath, &err) != Status::Ok || right.open(rpath, &err) != Status::Ok) {
        std::fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }

    if (verbose) {
        std::fprintf(stderr, "left  %llu samples, %zu segments\n",
                     (unsigned long long)left.info().total_samples,
                     left.info().segments.size());
        std::fprintf(stderr, "right %llu samples, %zu segments\n",
                     (unsigned long long)right.info().total_samples,
                     right.info().segments.size());
        size_t badl = 0;
        for (size_t i = 0; i < left.info().segments.size(); ++i) badl += !left.segment_readable(i);
        if (badl) {
            std::fprintf(stderr, "left unreadable segment(s):");
            for (size_t i = 0; i < left.info().segments.size(); ++i)
                if (!left.segment_readable(i))
                    std::fprintf(stderr, " [%zu] %s @%llu (%s)", i,
                                 left.info().segments[i].id_display.c_str(),
                                 (unsigned long long)left.info().segments[i].timeline_start,
                                 left.segment_problem(i).c_str());
            std::fprintf(stderr, "\n");
        }
    }

    const u64 common = std::min(left.info().total_samples, right.info().total_samples);
    Query whole = run_query(left, right, 0, common);
    Query sel = run_query(left, right, sel_begin(), sel_end());

    bool whole_ok = whole.status == Status::Ok && same_ranges(whole.ranges, expected_whole(damaged));
    bool sel_ok = sel.status == Status::Ok && same_ranges(sel.ranges, expected_selection(damaged));

    // Selection must equal whole ∩ selection.
    bool inter_ok = whole.status == Status::Ok && sel.status == Status::Ok;
    if (inter_ok) {
        std::vector<DiffRange> clip;
        for (const DiffRange& d : whole.ranges) {
            u64 b = std::max(d.begin, sel_begin()), e = std::min(d.end, sel_end());
            if (b < e) clip.push_back(DiffRange{d.kind, b, e});
        }
        inter_ok = same_ranges(sel.ranges, clip);
    }

    if (verbose) {
        print_ranges("whole-reel result", whole.ranges);
        print_ranges("selection result", sel.ranges);
    }

    auto round_end = std::chrono::steady_clock::now();
    double seconds = std::chrono::duration<double>(round_end - round_start).count();
    u64 peak = peak_rss_kb();

    std::printf("ROUND damaged=%d whole_ranges=%zu sel_ranges=%zu peak_rss_kb=%llu "
                "whole_ok=%d sel_ok=%d intersection_ok=%d seconds=%.3f\n",
                damaged ? 1 : 0, whole.ranges.size(), sel.ranges.size(),
                (unsigned long long)peak, whole_ok ? 1 : 0, sel_ok ? 1 : 0, inter_ok ? 1 : 0,
                seconds);
    if (!whole_ok || !sel_ok || !inter_ok) {
        std::fprintf(stderr, "compare error: %s\n",
                     whole.status != Status::Ok ? whole.error.c_str()
                     : sel.status != Status::Ok ? sel.error.c_str()
                                                : "range mismatch against reference");
        fail = 1;
    } else if (seconds > 4.0) {
        std::fprintf(stderr, "round took %.3f s (limit 4 s)\n", seconds);
        fail = 1;
    }
    return fail;
}
