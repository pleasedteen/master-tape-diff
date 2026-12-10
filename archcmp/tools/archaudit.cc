// tools/archaudit.cc -- C++ audition entry point for split archives.
//
// Usage:
//   archaudit verify <archive-dir-or-reel.acr> [--old <old-reel.acr>]
//              [--sel-begin N] [--sel-end N]
//              [--expect-bad K,K,...] [--expect-recovered K,K,...]
//              [--verbose]
//
// Opens the target through the same Reel interface as reelcmp/replay (a
// directory is an ARCM archive and triggers single-piece XOR recovery),
// re-verifies every readable segment through the decode path, optionally
// compares whole reel and selection against the intact old reel, checks that
// the selection equals whole ∩ selection and that the expected segment
// verdicts hold, and prints one machine-readable AUDIT line including the
// process peak RSS (VmHWM / ru_maxrss).  Exit status is non-zero if any
// check fails.
#include "archcmp/types.h"

#include <sys/resource.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace archcmp;

namespace {

u64 parse_count(const char* s) {
    std::string t = s;
    u64 mult = 1;
    if (!t.empty()) {
        char last = t.back();
        if (last == 'K' || last == 'k') { mult = 1000; t.pop_back(); }
        else if (last == 'M') { mult = 1000000; t.pop_back(); }
        else if (last == 'G') { mult = 1000000000ULL; t.pop_back(); }
        else if (last == 'i') {
            t.pop_back();
            if (!t.empty()) {
                char b = t.back();
                if (b == 'K' || b == 'k') { mult = 1u << 10; t.pop_back(); }
                else if (b == 'M') { mult = 1u << 20; t.pop_back(); }
                else if (b == 'G') { mult = 1u << 30; t.pop_back(); }
            }
        }
    }
    char* end = nullptr;
    unsigned long long v = std::strtoull(t.c_str(), &end, 0);
    if (end == t.c_str() || *end != '\0') {
        std::fprintf(stderr, "bad count: %s\n", s);
        std::exit(2);
    }
    return u64(v) * mult;
}

std::vector<size_t> parse_index_list(const std::string& s) {
    std::vector<size_t> out;
    if (s.empty()) return out;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t comma = s.find(',', pos);
        std::string tok = s.substr(pos, comma == std::string::npos ? std::string::npos
                                                                   : comma - pos);
        if (!tok.empty()) out.push_back(size_t(std::strtoull(tok.c_str(), nullptr, 10)));
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::string range_spec(const std::vector<DiffRange>& rs) {
    if (rs.empty()) return "-";
    std::string s;
    for (size_t i = 0; i < rs.size(); ++i) {
        if (i) s += ',';
        s += diff_kind_name(rs[i].kind);
        s += '[' + std::to_string(rs[i].begin) + ',' + std::to_string(rs[i].end) + ')';
    }
    return s;
}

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

Query run_query(const Reel& l, const Reel& r, u64 b, u64 e) {
    Query q;
    ReelError err;
    q.status = compare_range(l, r, b, e,
                             [&](const DiffRange& d) { q.ranges.push_back(d); return true; }, &err);
    if (q.status != Status::Ok) q.error = err.message;
    return q;
}

bool sets_equal(const std::vector<size_t>& got, const std::vector<size_t>& want) {
    return got == want;  // both sorted+unique
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::strcmp(argv[1], "verify") != 0) {
        std::fprintf(stderr, "usage: %s verify <archive-dir|reel.acr> [options]\n", argv[0]);
        return 2;
    }
    const char* target = argv[2];
    const char* old_path = nullptr;
    u64 sel_begin = 0, sel_end = 0;
    bool have_sel_end = false;
    std::string expect_bad_s, expect_rec_s;
    bool verbose = false;
    for (int i = 3; i < argc; ++i) {
        auto need = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", flag); std::exit(2); }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--old")) old_path = need("--old");
        else if (!std::strcmp(argv[i], "--sel-begin")) sel_begin = parse_count(need("--sel-begin"));
        else if (!std::strcmp(argv[i], "--sel-end")) { sel_end = parse_count(need("--sel-end")); have_sel_end = true; }
        else if (!std::strcmp(argv[i], "--expect-bad")) expect_bad_s = need("--expect-bad");
        else if (!std::strcmp(argv[i], "--expect-recovered")) expect_rec_s = need("--expect-recovered");
        else if (!std::strcmp(argv[i], "--verbose")) verbose = true;
        else { std::fprintf(stderr, "archaudit: bad arg %s\n", argv[i]); return 2; }
    }

    Reel target_reel;
    std::string err;
    if (target_reel.open(target, &err) != Status::Ok) {
        std::fprintf(stderr, "open target %s failed: %s\n", target, err.c_str());
        return 1;
    }

    const ReelInfo& ti = target_reel.info();
    std::vector<size_t> actual_bad, actual_rec;
    size_t readable = 0;
    for (size_t i = 0; i < ti.segments.size(); ++i) {
        if (target_reel.segment_readable(i)) ++readable;
        else actual_bad.push_back(i);
        if (target_reel.segment_recovered(i)) actual_rec.push_back(i);
    }

    if (verbose) {
        std::fprintf(stderr, "target %s (%s): %llu samples, %zu segments%s\n", target,
                     target_reel.is_archive() ? "ARCM archive" : "ACR1 reel",
                     (unsigned long long)ti.total_samples, ti.segments.size(),
                     actual_rec.empty() ? "" : ", recovery used");
        for (size_t i = 0; i < ti.segments.size(); ++i) {
            const Segment& s = ti.segments[i];
            std::fprintf(stderr, "  [%zu] %-16s [%llu,%llu) %llu samples %s%s%s\n", i,
                         s.id_display.c_str(), (unsigned long long)s.timeline_start,
                         (unsigned long long)s.timeline_end(),
                         (unsigned long long)s.sample_count,
                         target_reel.segment_readable(i) ? "readable" : "UNREADABLE",
                         target_reel.segment_recovered(i) ? " RECOVERED" : "",
                         target_reel.segment_readable(i) ? "" :
                             (std::string(" reason: ") + target_reel.segment_problem(i)).c_str());
        }
    }

    bool checks_ok = true;
    auto expect_bad = parse_index_list(expect_bad_s);
    auto expect_rec = parse_index_list(expect_rec_s);
    if (!expect_bad_s.empty() && !sets_equal(actual_bad, expect_bad)) {
        std::fprintf(stderr, "verdict mismatch: bad segments got {");
        for (size_t k : actual_bad) std::fprintf(stderr, " %zu", k);
        std::fprintf(stderr, "} want {");
        for (size_t k : expect_bad) std::fprintf(stderr, " %zu", k);
        std::fprintf(stderr, "}\n");
        checks_ok = false;
    }
    if (!expect_rec_s.empty() && !sets_equal(actual_rec, expect_rec)) {
        std::fprintf(stderr, "recovery mismatch: recovered got {");
        for (size_t k : actual_rec) std::fprintf(stderr, " %zu", k);
        std::fprintf(stderr, "} want {");
        for (size_t k : expect_rec) std::fprintf(stderr, " %zu", k);
        std::fprintf(stderr, "}\n");
        checks_ok = false;
    }

    // Archive-alone proof: re-decode and CRC every readable segment through
    // the public access path.
    size_t verified = 0;
    for (size_t i = 0; i < ti.segments.size(); ++i) {
        if (!target_reel.segment_readable(i)) continue;
        std::string verr;
        if (verify_segment(target_reel, i, &verr) != Status::Ok) {
            std::fprintf(stderr, "verify segment %zu failed: %s\n", i, verr.c_str());
            checks_ok = false;
        } else {
            ++verified;
        }
    }

    bool intersection_ok = true;
    size_t whole_n = 0, sel_n = 0;
    std::string whole_spec = "-", sel_spec = "-";

    if (old_path) {
        Reel old_reel;
        if (old_reel.open(old_path, &err) != Status::Ok) {
            std::fprintf(stderr, "open old reel %s failed: %s\n", old_path, err.c_str());
            return 1;
        }
        const u64 common = std::min(ti.total_samples, old_reel.info().total_samples);
        Query whole = run_query(target_reel, old_reel, 0, common);
        u64 sb = std::min(sel_begin, common);
        u64 se = have_sel_end ? std::min(sel_end, common) : common;
        if (sb > se) std::swap(sb, se);
        Query sel = run_query(target_reel, old_reel, sb, se);
        if (whole.status != Status::Ok) {
            std::fprintf(stderr, "whole query failed: %s\n", whole.error.c_str());
            checks_ok = false;
        }
        if (sel.status != Status::Ok) {
            std::fprintf(stderr, "selection query failed: %s\n", sel.error.c_str());
            checks_ok = false;
        }
        whole_n = whole.ranges.size();
        sel_n = sel.ranges.size();
        whole_spec = range_spec(whole.ranges);
        sel_spec = range_spec(sel.ranges);

        if (whole.status == Status::Ok && sel.status == Status::Ok) {
            std::vector<DiffRange> expect;
            for (const DiffRange& d : whole.ranges) {
                u64 b = std::max(d.begin, sb), e = std::min(d.end, se);
                if (b < e) expect.push_back(DiffRange{d.kind, b, e});
            }
            if (expect.size() != sel.ranges.size()) {
                intersection_ok = false;
            } else {
                for (size_t i = 0; i < expect.size(); ++i) {
                    if (expect[i].kind != sel.ranges[i].kind ||
                        expect[i].begin != sel.ranges[i].begin ||
                        expect[i].end != sel.ranges[i].end) {
                        intersection_ok = false;
                        break;
                    }
                }
            }
            if (!intersection_ok) {
                std::fprintf(stderr, "selection [%llu,%llu) is not whole ∩ selection\n",
                             (unsigned long long)sb, (unsigned long long)se);
                checks_ok = false;
            }
        }
        if (verbose) {
            std::fprintf(stderr, "whole vs old (%zu ranges): %s\n", whole_n, whole_spec.c_str());
            std::fprintf(stderr, "selection [%llu,%llu) (%zu ranges): %s\n",
                         (unsigned long long)sb, (unsigned long long)se, sel_n, sel_spec.c_str());
        }
    }

    const u64 rss = peak_rss_kb();
    const bool ok = checks_ok && intersection_ok;
    std::printf("AUDIT ok=%d rss_kb=%llu archive=%d segments=%zu readable=%zu bad=%zu "
                "recovered=%zu verified=%zu old=%s whole_ranges=%zu sel_ranges=%zu "
                "intersection_ok=%d whole_spec=%s sel_spec=%s\n",
                ok ? 1 : 0, (unsigned long long)rss, target_reel.is_archive() ? 1 : 0,
                ti.segments.size(), readable, actual_bad.size(), actual_rec.size(),
                verified, old_path ? old_path : "-", whole_n, sel_n,
                intersection_ok ? 1 : 0, whole_spec.c_str(), sel_spec.c_str());
    return ok ? 0 : 1;
}
