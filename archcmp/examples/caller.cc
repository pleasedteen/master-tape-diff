// examples/caller.cc -- an independent C++ caller of libarchcmp.
//
// Links only build/libarchcmp.a.  Opens both reels given on the command line,
// runs one whole-reel query and one selection query, prints the merged
// ranges and the process peak resident set.
//
// Usage: build/caller <left> <right> [sel_begin sel_end]
#include "archcmp/types.h"

#include <cstdio>
#include <cstdlib>
#include <sys/resource.h>
#include <vector>

using namespace archcmp;

static void print_ranges(const char* label, const std::vector<DiffRange>& v) {
    std::printf("%s: %zu range(s)\n", label, v.size());
    for (const DiffRange& d : v)
        std::printf("  %-22s [%llu,%llu) %llu samples\n", diff_kind_name(d.kind),
                    (unsigned long long)d.begin, (unsigned long long)d.end,
                    (unsigned long long)(d.end - d.begin));
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <left> <right> [sel_begin sel_end]\n", argv[0]);
        return 2;
    }
    u64 sb = argc > 4 ? std::strtoull(argv[3], nullptr, 10) : 0;
    u64 se = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 0;

    Reel l, r;
    std::string err;
    if (l.open(argv[1], &err) != Status::Ok || r.open(argv[2], &err) != Status::Ok) {
        std::fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }
    std::printf("opened: %s (%zu segments), %s (%zu segments)\n", argv[1],
                l.info().segments.size(), argv[2], r.info().segments.size());

    std::vector<DiffRange> whole, sel;
    ReelError re;
    compare_whole(l, r, [&](const DiffRange& d) { whole.push_back(d); return true; }, &re);
    print_ranges("whole", whole);

    if (se > sb) {
        compare_range(l, r, sb, se, [&](const DiffRange& d) { sel.push_back(d); return true; }, &re);
        print_ranges("selection", sel);
    }

    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
    std::printf("peak RSS: %llu KiB\n", (unsigned long long)ru.ru_maxrss);
    return 0;
}
