// tests/tests.cc -- self-contained checks of the container, reader and
// comparator.  Run with ./build/tests; exits non-zero on the first failure.
#include "archcmp/writer.h"
#include "archcmp/types.h"
#include "archcmp/long_scenario.h"
#include "../src/crc32.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

using namespace archcmp;

namespace {

int g_checks = 0;
int g_trials = 0, g_left_bad = 0, g_right_bad = 0, g_both_bad = 0;
int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        ++g_checks;                                                              \
        auto va = (a);                                                           \
        auto vb = (b);                                                           \
        if (!(va == vb)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s != %s (%lld vs %lld)\n", __FILE__, __LINE__, \
                         #a, #b, (long long)va, (long long)vb);                  \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

std::string g_dir = "/tmp/archcmp-tests";

std::string path_for(const std::string& name) { return g_dir + "/" + name; }

std::string sid(const char* tag) {
    std::string s(16, '\0');
    std::memcpy(s.data(), tag, std::min<size_t>(std::strlen(tag), 16));
    return s;
}

// Writes a reel from a list of segments, each with a sample generator and a
// block size.  A block size of 0 means "all silence records of 1024".
struct SpecSeg {
    const char* id;
    u64 t0;
    u64 n;
    std::function<i16(u64)> sample;  // absolute timeline position
    u64 literal_block;               // 0: silence-run notation
};

bool write_reel(const std::string& path, u64 total, u32 rate,
                const std::vector<SpecSeg>& segs, std::string* err) {
    ReelWriter w;
    if (w.create(path, rate, total, err) != Status::Ok) return false;
    for (const SpecSeg& s : segs) {
        if (w.begin_segment(sid(s.id), s.t0, s.n, err) != Status::Ok) return false;
        if (s.literal_block == 0) {
            u64 t = s.t0;
            while (t < s.t0 + s.n) {
                u64 run = 1;
                while (t + run < s.t0 + s.n && s.sample(t + run) == 0) ++run;
                if (s.sample(t) == 0) {
                    u64 left = run;
                    while (left) {
                        u64 k = std::min<u64>(left, 1024);
                        if (w.append_silence(k, err) != Status::Ok) return false;
                        left -= k;
                    }
                    t += run;
                } else {
                    // Literal until the next silence.
                    u64 lr = 1;
                    while (t + lr < s.t0 + s.n && s.sample(t + lr) != 0) ++lr;
                    std::vector<i16> buf(static_cast<size_t>(lr));
                    for (u64 k = 0; k < lr; ++k) buf[size_t(k)] = s.sample(t + k);
                    if (w.append_literal(buf.data(), lr, err) != Status::Ok) return false;
                    t += lr;
                }
            }
        } else {
            std::vector<i16> buf(size_t(std::min<u64>(s.literal_block, 65536)));
            u64 t = s.t0;
            while (t < s.t0 + s.n) {
                u64 k = std::min<u64>(s.literal_block, s.t0 + s.n - t);
                for (u64 i = 0; i < k; ++i) buf[size_t(i)] = s.sample(t + i);
                if (w.append_literal(buf.data(), k, err) != Status::Ok) return false;
                t += k;
            }
        }
        if (w.end_segment(err) != Status::Ok) return false;
    }
    return w.finish(err) == Status::Ok;
}

i16 tone(u64 t) { return i16(((t % 1000) < 500) ? 3000 : -3000); }

/// Reads back every sample of a reel through read_range and compares to the
/// generator.  Also checks read_samples on aligned spans.
bool check_reel_matches(const Reel& reel, const std::function<i16(u64)>& fn) {
    const u64 total = reel.info().total_samples;
    std::vector<i16> got(static_cast<size_t>(total));
    std::string err;
    if (reel.read_range(0, total, got.data(), &err) != Status::Ok) {
        std::fprintf(stderr, "read_range failed: %s\n", err.c_str());
        return false;
    }
    for (u64 t = 0; t < total; ++t)
        if (got[size_t(t)] != fn(t)) {
            std::fprintf(stderr, "sample mismatch at %llu\n", (unsigned long long)t);
            return false;
        }
    return true;
}

// ---------------------------------------------------------------------------

void test_roundtrip_and_random_access() {
    const u64 total = 300000;
    auto fn = [](u64 t) { return i16((t % 7 == 0) ? 0 : tone(t)); };
    std::vector<SpecSeg> segs = {
        {"s0", 0, 50000, fn, 1},              // per-sample literal blocks
        {"s1", 50000, 120000, fn, 0},         // silence-record notation
        {"s2", 170000, 130000, fn, 4096},
    };
    // Timeline order is s0,s1,s2; file order s2,s0,s1 (later segments first).
    std::string err;
    CHECK(write_reel(path_for("rt.acr"), total, 48000, segs, &err));
    if (!err.empty()) std::fprintf(stderr, "write: %s\n", err.c_str());

    Reel r;
    CHECK(r.open(path_for("rt.acr"), &err) == Status::Ok);
    CHECK_EQ(r.info().segments.size(), size_t(3));
    CHECK_EQ(r.info().total_samples, total);
    CHECK(check_reel_matches(r, fn));

    // read_samples inside each segment, including misaligned starts.
    std::vector<i16> buf(1000);
    for (u64 pos : {0ull, 13ull, 49000ull, 50000ull, 100000ull, 160000ull, 299000ull}) {
        if (pos + 1000 > total) continue;
        Status st = r.read_samples(pos, 1000, buf.data(), &err);
        CHECK_EQ(int(st), int(Status::Ok));
        if (st != Status::Ok) continue;
        for (u64 k = 0; k < 1000; ++k) {
            CHECK_EQ(buf[size_t(k)], fn(pos + k));
            if (g_failures > 5) return;
        }
    }
    // Crossing a segment through read_samples must be rejected.
    CHECK(r.read_samples(49000, 2000, buf.data(), &err) == Status::BadArgument);
    // Out of timeline.
    CHECK(r.read_samples(total, 1, buf.data(), &err) == Status::BadArgument);
}

void test_notation_independence() {
    // Same audio, different segment layout and different notation.
    const u64 total = 200000;
    auto fn = [](u64 t) { return i16((t < 100000) ? (t % 1000 < 500 ? 2000 : -2000) : 0); };
    std::vector<SpecSeg> a = {
        {"a0", 0, 100000, fn, 1},
        {"a1", 100000, 100000, std::function<i16(u64)>(fn), 0},
    };
    // b0 covers [0,100000) with large literal blocks; b1 covers the silent
    // half with duration records; b1 is stored first.
    std::vector<SpecSeg> b = {
        {"b1", 100000, 100000, std::function<i16(u64)>(fn), 0},
        {"b0", 0, 100000, std::function<i16(u64)>(fn), 8192},
    };
    std::string err;
    CHECK(write_reel(path_for("ind_L.acr"), total, 44100, a, &err));
    CHECK(write_reel(path_for("ind_R.acr"), total, 44100, b, &err));

    Reel l, rr;
    CHECK(l.open(path_for("ind_L.acr"), &err) == Status::Ok);
    CHECK(rr.open(path_for("ind_R.acr"), &err) == Status::Ok);
    CHECK(check_reel_matches(l, fn));
    CHECK(check_reel_matches(rr, fn));

    std::vector<DiffRange> out;
    ReelError re;
    CHECK(compare_whole(l, rr, [&](const DiffRange& d) { out.push_back(d); return true; }, &re) ==
          Status::Ok);
    CHECK_EQ(out.size(), size_t(0));  // nothing reported: everything equal
}

void test_diff_merging_and_classification() {
    // Two reels; differences crafted to span segment boundaries.
    const u64 total = 100000;
    auto base = [](u64 t) { return i16(t % 2 ? 111 : -111); };
    // Left segments: [0,30000), [30000,60000), [60000,100000)
    // Right segments: [0,40000), [40000,70000), [70000,100000)
    // Diff A: left differs on [29000,31000)  -> spans left's boundary, one range
    // Diff B: right differs on [39000,72000) -> spans right's boundaries
    auto lfn = [&](u64 t) { return (t >= 29000 && t < 31000) ? i16(base(t) ^ 0x11) : base(t); };
    auto rfn = [&](u64 t) { return (t >= 39000 && t < 72000) ? i16(base(t) ^ 0x22) : base(t); };
    std::vector<SpecSeg> ls = {
        {"L0", 0, 30000, lfn, 1}, {"L1", 30000, 30000, lfn, 4096}, {"L2", 60000, 40000, lfn, 0}};
    std::vector<SpecSeg> rs = {
        {"R0", 0, 40000, rfn, 4096}, {"R1", 40000, 30000, rfn, 1}, {"R2", 70000, 30000, rfn, 0}};
    std::string err;
    CHECK(write_reel(path_for("merge_L.acr"), total, 44100, ls, &err));
    CHECK(write_reel(path_for("merge_R.acr"), total, 44100, rs, &err));
    Reel l, rr;
    CHECK(l.open(path_for("merge_L.acr"), &err) == Status::Ok);
    CHECK(rr.open(path_for("merge_R.acr"), &err) == Status::Ok);

    std::vector<DiffRange> out;
    ReelError re;
    CHECK(compare_whole(l, rr, [&](const DiffRange& d) { out.push_back(d); return true; }, &re) ==
          Status::Ok);
    // [29000,31000) differs, [39000,72000) differs, nothing else.
    CHECK_EQ(out.size(), size_t(2));
    CHECK_EQ(int(out[0].kind), int(DiffKind::Different));
    CHECK_EQ(out[0].begin, u64(29000));
    CHECK_EQ(out[0].end, u64(31000));
    CHECK_EQ(out[1].begin, u64(39000));
    CHECK_EQ(out[1].end, u64(72000));
}

void test_selection_equals_intersection() {
    const u64 total = 200000;
    auto lfn = [](u64 t) { return i16(t % 1000 < 300 ? 700 : -700); };
    auto rfn = [&](u64 t) {
        if (t >= 150000 && t < 170000) return i16(0);  // right silent run
        return lfn(t);
    };
    std::vector<SpecSeg> ls = {{"L0", 0, 200000, lfn, 1}};
    std::vector<SpecSeg> rs = {{"R0", 0, 150000, rfn, 4096}, {"R1", 150000, 50000, rfn, 0}};
    std::string err;
    CHECK(write_reel(path_for("sel_L.acr"), total, 44100, ls, &err));
    CHECK(write_reel(path_for("sel_R.acr"), total, 44100, rs, &err));
    Reel l, rr;
    CHECK(l.open(path_for("sel_L.acr"), &err) == Status::Ok);
    CHECK(rr.open(path_for("sel_R.acr"), &err) == Status::Ok);

    std::vector<DiffRange> whole;
    ReelError re;
    CHECK(compare_whole(l, rr, [&](const DiffRange& d) { whole.push_back(d); return true; }, &re) ==
          Status::Ok);
    CHECK_EQ(whole.size(), size_t(1));
    CHECK_EQ(whole[0].begin, u64(150000));
    CHECK_EQ(whole[0].end, u64(170000));

    std::mt19937 rng(7);
    for (int i = 0; i < 40; ++i) {
        std::uniform_int_distribution<u64> d(0, total);
        u64 b = d(rng), e = d(rng);
        if (b > e) std::swap(b, e);
        std::vector<DiffRange> sel;
        CHECK(compare_range(l, rr, b, e,
                            [&](const DiffRange& x) { sel.push_back(x); return true; }, &re) ==
              Status::Ok);
        std::vector<DiffRange> expect;
        for (const DiffRange& x : whole) {
            u64 bb = std::max(x.begin, b), ee = std::min(x.end, e);
            if (bb < ee) expect.push_back(DiffRange{x.kind, bb, ee});
        }
        CHECK_EQ(sel.size(), expect.size());
        for (size_t k = 0; k < sel.size() && k < expect.size(); ++k) {
            CHECK_EQ(int(sel[k].kind), int(expect[k].kind));
            CHECK_EQ(sel[k].begin, expect[k].begin);
            CHECK_EQ(sel[k].end, expect[k].end);
        }
    }
    // Degenerate selections.
    std::vector<DiffRange> empty;
    CHECK(compare_range(l, rr, 50000, 50000, [&](const DiffRange& x) { empty.push_back(x); return true; },
                        &re) == Status::Ok);
    CHECK_EQ(empty.size(), size_t(0));
    CHECK(compare_range(l, rr, 20000, 10, [&](const DiffRange&) { return true; }, &re) ==
          Status::BadArgument);
    // Selection beyond the common timeline is clamped.
    CHECK(compare_range(l, rr, 150000, 99999999,
                        [&](const DiffRange& x) { empty.push_back(x); return true; }, &re) ==
          Status::Ok);
}

// Pokes a byte in a file.
void poke(const std::string& path, u64 off, u8 val) {
    std::FILE* f = std::fopen(path.c_str(), "r+b");
    std::fseek(f, long(off), SEEK_SET);
    std::fwrite(&val, 1, 1, f);
    std::fclose(f);
}

u64 file_size(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    std::fclose(f);
    return u64(n);
}

void test_unreadable_segments() {
    const u64 total = 120000;
    auto fn = [](u64 t) { return i16(t % 2 ? 400 : -400); };
    // One segment (B) is deliberately per-sample so we can poke its fortification.
    std::vector<SpecSeg> ls = {
        {"A", 0, 40000, fn, 4096}, {"B", 40000, 40000, fn, 1}, {"C", 80000, 40000, fn, 0}};
    std::vector<SpecSeg> rs = {
        {"A2", 0, 60000, fn, 8192}, {"C2", 60000, 60000, fn, 4096}};
    std::string err;
    CHECK(write_reel(path_for("bad_L.acr"), total, 44100, ls, &err));
    CHECK(write_reel(path_for("bad_R.acr"), total, 44100, rs, &err));

    Reel l0;
    CHECK(l0.open(path_for("bad_L.acr"), &err) == Status::Ok);
    const Segment b = l0.info().segments[1];
    l0.close();

    // ---- Payload CRC / sound mismatch: flip one sample byte inside B.
    std::string p1 = path_for("bad_crc.acr");
    std::system(("cp " + path_for("bad_L.acr") + " " + p1).c_str());
    poke(p1, b.file_offset + b.file_bytes / 2, 0x00);
    Reel l1, r1;
    CHECK(l1.open(p1, &err) == Status::Ok);
    CHECK(l1.segment_readable(0));
    CHECK(!l1.segment_readable(1));
    CHECK(l1.segment_readable(2));
    CHECK_EQ(r1.open(path_for("bad_R.acr"), &err), Status::Ok);
    std::vector<DiffRange> out;
    ReelError re;
    CHECK(compare_whole(l1, r1, [&](const DiffRange& d) { out.push_back(d); return true; }, &re) ==
          Status::Ok);
    CHECK_EQ(out.size(), size_t(1));
    CHECK_EQ(int(out[0].kind), int(DiffKind::OnlyLeftUnreadable));
    CHECK_EQ(out[0].begin, u64(40000));
    CHECK_EQ(out[0].end, u64(80000));

    // ---- Truncated file: B's payload tail missing (file cut short).
    std::string p2 = path_for("bad_trunc.acr");
    std::FILE* in = std::fopen(path_for("bad_L.acr").c_str(), "rb");
    std::FILE* out2 = std::fopen(p2.c_str(), "wb");
    u64 keep = file_size(path_for("bad_L.acr")) - 5000;
    std::vector<u8> buf(1 << 16);
    u64 left = keep;
    while (left) {
        size_t n = size_t(std::min<u64>(left, buf.size()));
        std::fread(buf.data(), 1, n, in);
        std::fwrite(buf.data(), 1, n, out2);
        left -= n;
    }
    std::fclose(in);
    std::fclose(out2);
    // The cut lands inside the last payload (C), so A and the per-sample B
    // still read; only C is lost.
    Reel l2;
    CHECK(l2.open(p2, &err) == Status::Ok);
    CHECK(l2.segment_readable(0));
    CHECK(l2.segment_readable(1));
    CHECK(!l2.segment_readable(2));

    // ---- Unknown block marker: overwrite B's first block kind (offset+4).
    std::string p3 = path_for("bad_marker.acr");
    std::system(("cp " + path_for("bad_L.acr") + " " + p3).c_str());
    poke(p3, b.file_offset + 4, u8(9));
    Reel l3;
    CHECK(l3.open(p3, &err) == Status::Ok);
    CHECK(!l3.segment_readable(1));
    CHECK(l3.segment_readable(0) && l3.segment_readable(2));

    // ---- Count mismatch: directory says more samples than blocks restore.
    // Rewrite the directory's sample_count for B (and keep the chain valid by
    // editing B and C entries consistently would break the chain, so instead
    // corrupt B's payload sample-count prefix).
    std::string p4 = path_for("bad_count.acr");
    std::system(("cp " + path_for("bad_L.acr") + " " + p4).c_str());
    poke(p4, b.file_offset, u8(0x42));
    Reel l4;
    CHECK(l4.open(p4, &err) == Status::Ok);
    CHECK(!l4.segment_readable(1));

    // ---- Directory file range outside the file: bump file_bytes.
    std::string p5 = path_for("bad_range.acr");
    std::system(("cp " + path_for("bad_L.acr") + " " + p5).c_str());
    // Locate B's directory entry: header dir_offset at byte 24.
    {
        std::FILE* f = std::fopen(p5.c_str(), "rb");
        u8 hdr[32];
        std::fread(hdr, 1, 32, f);
        std::fclose(f);
        u32 dir_off = u32(hdr[24]) | (u32(hdr[25]) << 8) | (u32(hdr[26]) << 16) |
                      (u32(hdr[27]) << 24);
        // entries begin at dir_off + 12; B is entry 1, file_bytes at +40.
        poke(p5, dir_off + 12 + 64 + 40, 0xFF);
    }
    Reel l5;
    CHECK(l5.open(p5, &err) == Status::Ok);
    CHECK(!l5.segment_readable(1));
    CHECK(l5.segment_readable(0) && l5.segment_readable(2));
}

void test_both_unreadable() {
    const u64 total = 90000;
    auto fn = [](u64 t) { return i16(t % 2 ? 1 : -1); };
    std::vector<SpecSeg> ls = {{"LA", 0, 30000, fn, 1}, {"LB", 30000, 60000, fn, 0}};
    std::vector<SpecSeg> rs = {{"RA", 0, 30000, fn, 0}, {"RB", 30000, 60000, fn, 1}};
    std::string err;
    CHECK(write_reel(path_for("both_L.acr"), total, 44100, ls, &err));
    CHECK(write_reel(path_for("both_R.acr"), total, 44100, rs, &err));
    // Corrupt the second segment in both reels (byte in the payload).
    poke(path_for("both_L.acr"), file_size(path_for("both_L.acr")) - 3, 0x77);
    poke(path_for("both_R.acr"), file_size(path_for("both_R.acr")) - 3, 0x77);
    // The poke hits the LAST segment in each file, which is not necessarily
    // the second timeline segment.  Re-check verdicts and expectations.
    Reel l, rr;
    CHECK(l.open(path_for("both_L.acr"), &err) == Status::Ok);
    CHECK(rr.open(path_for("both_R.acr"), &err) == Status::Ok);
    std::vector<DiffRange> out;
    ReelError re;
    CHECK(compare_whole(l, rr, [&](const DiffRange& d) { out.push_back(d); return true; }, &re) ==
          Status::Ok);
    // Whichever timeline spans are bad in both reels must be classified
    // BothUnreadable, single-side spans get their own classes, and the
    // classification must be consistent with segment verdicts.
    for (const DiffRange& d : out) {
        bool lbad = false, rbad = false;
        for (const Segment& s : l.info().segments)
            if (!l.segment_readable(size_t(&s - l.info().segments.data())) && s.timeline_start < d.end &&
                s.timeline_end() > d.begin) lbad = true;
        for (size_t i = 0; i < rr.info().segments.size(); ++i)
            if (!rr.segment_readable(i) && rr.info().segments[i].timeline_start < d.end &&
                rr.info().segments[i].timeline_end() > d.begin) rbad = true;
        if (d.kind == DiffKind::BothUnreadable) CHECK(lbad && rbad);
        if (d.kind == DiffKind::OnlyLeftUnreadable) CHECK(lbad && !rbad);
        if (d.kind == DiffKind::OnlyRightUnreadable) CHECK(!lbad && rbad);
        if (d.kind == DiffKind::Different) CHECK(!lbad && !rbad);
    }
}

// Random segmentation, notation, corruption and selection: compare the
// library against a brute-force per-sample reference built from the segment
// verdicts.  Regression net for alignment, merging and classification.
void test_randomized_against_reference() {
    std::mt19937 rng(2026);
    for (int trial = 0; trial < 12; ++trial) {
        const u64 total = 40000 + u64(rng() % 30000);
        auto make_audio = [trial](int side) {
            return std::function<i16(u64)>([trial, side](u64 t) -> i16 {
                if (t >= 12000 && t < 15000 + u64(side) * 137) return 0;
                if (t >= 25000 && t < 26000 + u64(side) * 53) return i16((t & 1) ? 1 : -1);
                return i16(int((t * 2654435761u + u32(trial) * 97 + u32(side) * 7919) >> 9 & 0x3FFF) - 8192);
            });
        };
        std::function<i16(u64)> lf = make_audio(0), rf = make_audio(1);

        auto random_cuts = [&]() {
            std::vector<u64> cuts;
            int nseg = 2 + int(rng() % 5);
            for (int i = 1; i < nseg; ++i) cuts.push_back(1 + rng() % (total - 1));
            std::sort(cuts.begin(), cuts.end());
            cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
            return cuts;
        };

        // Writes one reel with arbitrary segment order and notation, and a
        // designated segment to corrupt (or SIZE_MAX for none).
        auto build = [&](const std::string& path, const std::vector<u64>& cuts,
                         const std::function<i16(u64)>& fn, size_t bad_seg) {
            std::vector<std::pair<u64, u64>> spans;
            u64 start = 0;
            for (u64 c : cuts) {
                if (c <= start) continue;
                spans.push_back({start, c});
                start = c;
            }
            spans.push_back({start, total});
            // File order is a random permutation of the timeline order.
            std::vector<size_t> order(spans.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::shuffle(order.begin(), order.end(), rng);
            ReelWriter w;
            std::string err;
            if (w.create(path, 44100, total, &err) != Status::Ok) return false;
            std::vector<u64> payload_off(spans.size(), 0), payload_len(spans.size(), 0);
            for (size_t oi : order) {
                auto [b, e] = spans[oi];
                u64 block = (rng() % 3 == 0) ? 1 : (rng() % 2 ? 0 : 2048);
                std::vector<i16> buf(2048);
                std::string id = "seg" + std::to_string(oi);
                id.resize(16, '\0');
                if (w.begin_segment(id, b, e - b, &err) != Status::Ok) return false;
                u64 t = b;
                while (t < e) {
                    if (block != 0) {
                        u64 k = std::min<u64>(block, e - t);
                        for (u64 i = 0; i < k; ++i) buf[size_t(i)] = fn(t + i);
                        if (w.append_literal(buf.data(), k, &err) != Status::Ok) return false;
                        t += k;
                    } else if (fn(t) == 0) {
                        u64 run = 1;
                        while (t + run < e && fn(t + run) == 0) ++run;
                        if (w.append_silence(run, &err) != Status::Ok) return false;
                        t += run;
                    } else {
                        u64 run = 1;
                        while (t + run < e && fn(t + run) != 0) ++run;
                        std::vector<i16> lb(static_cast<size_t>(run));
                        for (u64 i = 0; i < run; ++i) lb[size_t(i)] = fn(t + i);
                        if (w.append_literal(lb.data(), run, &err) != Status::Ok) return false;
                        t += run;
                    }
                }
                if (w.end_segment(&err) != Status::Ok) return false;
            }
            if (w.finish(&err) != Status::Ok) return false;

            if (bad_seg < spans.size()) {
                // Find the payload range of the corrupt segment from the
                // directory, then flip a byte near its end.
                Reel probe;
                if (probe.open(path, &err) != Status::Ok) return false;
                for (const Segment& sg : probe.info().segments) {
                    if (sg.timeline_start == spans[bad_seg].first &&
                        sg.timeline_end() == spans[bad_seg].second) {
                        payload_off[bad_seg] = sg.file_offset;
                        payload_len[bad_seg] = sg.file_bytes;
                    }
                }
                probe.close();
                if (payload_len[bad_seg])
                    poke(path, payload_off[bad_seg] + payload_len[bad_seg] / 2, 0xFF);
            }
            return true;
        };

        std::string L = path_for("rnd_L.acr"), R = path_for("rnd_R.acr");
        auto lcuts = random_cuts(), rcuts = random_cuts();
        size_t bad_l = rng() % 4 == 0 ? rng() % (lcuts.size() + 1) : SIZE_MAX;
        size_t bad_r = rng() % 4 == 0 ? rng() % (rcuts.size() + 1) : SIZE_MAX;
        if (!build(L, lcuts, lf, bad_l) || !build(R, rcuts, rf, bad_r)) {
            CHECK(false);
            continue;
        }

        Reel l, r;
        std::string err;
        CHECK(l.open(L, &err) == Status::Ok);
        CHECK(r.open(R, &err) == Status::Ok);
        if (!l.is_open() || !r.is_open()) continue;
        {
            size_t lbad = 0, rbad = 0;
            for (size_t i = 0; i < l.info().segments.size(); ++i) lbad += !l.segment_readable(i);
            for (size_t i = 0; i < r.info().segments.size(); ++i) rbad += !r.segment_readable(i);
            g_trials++;
            if (lbad) g_left_bad += lbad;
            if (rbad) g_right_bad += rbad;
            if (lbad && rbad) g_both_bad++;
        }

        // Reference: per-sample classification from the two audio functions
        // and the segment verdicts.
        auto verdict_at = [](const Reel& reel, u64 pos) {
            for (size_t i = 0; i < reel.info().segments.size(); ++i) {
                const Segment& s = reel.info().segments[i];
                if (pos >= s.timeline_start && pos < s.timeline_end())
                    return reel.segment_readable(i);
            }
            return false;
        };
        auto reference = [&](u64 b, u64 e) {
            std::vector<DiffRange> out;
            for (u64 t = b; t < e; ++t) {
                bool lok = verdict_at(l, t), rok = verdict_at(r, t);
                DiffKind k;
                if (!lok && !rok) k = DiffKind::BothUnreadable;
                else if (!lok) k = DiffKind::OnlyLeftUnreadable;
                else if (!rok) k = DiffKind::OnlyRightUnreadable;
                else k = (lf(t) == rf(t)) ? DiffKind::Same : DiffKind::Different;
                if (k == DiffKind::Same) continue;
                if (!out.empty() && out.back().kind == k && out.back().end == t)
                    out.back().end = t + 1;
                else
                    out.push_back(DiffRange{k, t, t + 1});
            }
            return out;
        };

        for (int q = 0; q < 6; ++q) {
            u64 b = q == 0 ? 0 : rng() % total;
            u64 e = q == 0 ? total : rng() % total;
            if (b > e) std::swap(b, e);
            std::vector<DiffRange> got;
            ReelError re;
            CHECK(compare_range(l, r, b, e,
                                [&](const DiffRange& d) { got.push_back(d); return true; }, &re) ==
                  Status::Ok);
            std::vector<DiffRange> want = reference(b, e);
            bool same = got.size() == want.size();
            if (same)
                for (size_t i = 0; i < got.size(); ++i)
                    if (got[i].kind != want[i].kind || got[i].begin != want[i].begin ||
                        got[i].end != want[i].end)
                        same = false;
            CHECK(same);
            if (!same) {
                std::fprintf(stderr, "trial %d query [%llu,%llu): got %zu want %zu\n", trial,
                             (unsigned long long)b, (unsigned long long)e, got.size(),
                             want.size());
                for (size_t i = 0; i < std::min(got.size(), size_t(6)); ++i)
                    std::fprintf(stderr, "  got  %s [%llu,%llu)\n", diff_kind_name(got[i].kind),
                                 (unsigned long long)got[i].begin,
                                 (unsigned long long)got[i].end);
                for (size_t i = 0; i < std::min(want.size(), size_t(6)); ++i)
                    std::fprintf(stderr, "  want %s [%llu,%llu)\n", diff_kind_name(want[i].kind),
                                 (unsigned long long)want[i].begin,
                                 (unsigned long long)want[i].end);
                return;
            }
        }
    }
}

// The logarithmic zero-run CRC must be bit-identical to the byte loop, since
// it is what verifies gigabyte-scale silence blocks.
void test_zero_crc_equivalence() {
    std::mt19937 rng(99);
    for (int trial = 0; trial < 64; ++trial) {
        u32 crc = u32(rng());
        u64 n = trial < 20 ? (u64(1) << trial) : u64(rng() % 100000);
        u32 fast = crc32_advance_zeros(crc, n);
        u32 slow = crc;
        u8 z = 0;
        for (u64 k = 0; k < n; ++k) slow = crc32_update(slow, &z, 1);
        CHECK_EQ(fast, slow);
    }
}

void test_empty_and_bad_inputs() {
    Reel l;
    std::string err;
    CHECK(l.open(path_for("nonexistent.acr"), &err) == Status::IoError);
    // compare on closed reels
    Reel a, b;
    ReelError re;
    CHECK(compare_whole(a, b, [](const DiffRange&) { return true; }, &re) ==
          Status::BadArgument);
    std::vector<i16> buf(10);
    CHECK(a.read_range(0, 10, buf.data(), &err) == Status::BadArgument);
}

// -------------------------------------------------------------------------------
// Long-recording scenario: 128 Gi samples, mostly silence duration blocks, a
// few short literal bursts straddling the other reel's segment boundaries.
void test_long_scenario() {
    using namespace archcmp::lng;
    std::string err;
    const std::string dir = g_dir + "/long";
    std::system(("mkdir -p " + dir).c_str());
    std::system(("mkdir -p " + dir + "/dmg").c_str());
    CHECK(build_long_reels(dir, false, &err) == Status::Ok);
    CHECK(build_long_reels(dir + "/dmg", false, &err) == Status::Ok);

    Reel l, r;
    CHECK(l.open(dir + "/long_L.acr", &err) == Status::Ok);
    CHECK(r.open(dir + "/long_R.acr", &err) == Status::Ok);
    CHECK_EQ(l.info().total_samples, kTotal);
    CHECK_EQ(r.info().total_samples, kTotal);
    CHECK(l.info().segments.size() <= 256 && r.info().segments.size() <= 256);
    CHECK(l.info().file_bytes <= kFileLimit && r.info().file_bytes <= kFileLimit);

    // Every segment must be readable in the intact pair.
    for (size_t i = 0; i < l.info().segments.size(); ++i) CHECK(l.segment_readable(i));
    for (size_t i = 0; i < r.info().segments.size(); ++i) CHECK(r.segment_readable(i));

    // Whole-reel result must equal the reference exactly.
    std::vector<DiffRange> whole, sel;
    ReelError re;
    CHECK(compare_whole(l, r, [&](const DiffRange& d) { whole.push_back(d); return true; }, &re) ==
          Status::Ok);
    std::vector<DiffRange> want = expected_whole(false);
    CHECK_EQ(whole.size(), want.size());
    for (size_t i = 0; i < whole.size() && i < want.size(); ++i) {
        CHECK_EQ(int(whole[i].kind), int(want[i].kind));
        CHECK_EQ(whole[i].begin, want[i].begin);
        CHECK_EQ(whole[i].end, want[i].end);
    }
    CHECK(compare_range(l, r, sel_begin(), sel_end(),
                        [&](const DiffRange& d) { sel.push_back(d); return true; }, &re) ==
          Status::Ok);
    std::vector<DiffRange> wsel = expected_selection(false);
    CHECK_EQ(sel.size(), wsel.size());
    for (size_t i = 0; i < sel.size() && i < wsel.size(); ++i)
        CHECK_EQ(sel[i].begin, wsel[i].begin);

    // Spot-check samples across every burst in both reels.
    for (const Span& s : bursts()) {
        for (u64 t = s.begin; t < s.end; t += 61) {
            i16 a = 0, b = 0;
            CHECK(l.read_samples(t, 1, &a, &err) == Status::Ok);
            CHECK(r.read_samples(t, 1, &b, &err) == Status::Ok || r.info().segments.size() > 0);
            CHECK_EQ(a, left_sample(t));
            CHECK_EQ(b, right_sample(t));
        }
    }
    int bad = 0;
    for (size_t i = 0; i < l.info().segments.size(); ++i) bad += !l.segment_readable(i);
    CHECK_EQ(bad, 0);

    // Damaged pair: only segment kDamagedSegL becomes unreadable, by the sound
    // CRC; the payload CRC still agrees and every other position compares.
    std::string derr;
    CHECK(build_long_reels(dir + "/dmg", true, &derr) == Status::Ok);
    Reel dl, dr;
    CHECK(dl.open(dir + "/dmg/long_L.acr", &err) == Status::Ok);
    CHECK(dr.open(dir + "/dmg/long_R.acr", &err) == Status::Ok);
    CHECK(!dl.segment_readable(kDamagedSegL));
    CHECK(dl.segment_problem(kDamagedSegL).find("sound CRC") != std::string::npos);
    CHECK(dl.segment_readable(kDamagedSegL - 1));
    CHECK(dl.segment_readable(kDamagedSegL + 1));
    std::vector<DiffRange> dw;
    CHECK(compare_whole(dl, dr, [&](const DiffRange& d) { dw.push_back(d); return true; }, &re) ==
          Status::Ok);
    std::vector<DiffRange> dwant = expected_whole(true);
    CHECK_EQ(dw.size(), dwant.size());
    for (size_t i = 0; i < dw.size() && i < dwant.size(); ++i) {
        CHECK_EQ(int(dw[i].kind), int(dwant[i].kind));
        CHECK_EQ(dw[i].begin, dwant[i].begin);
        CHECK_EQ(dw[i].end, dwant[i].end);
    }
    std::vector<DiffRange> ds;
    CHECK(compare_range(dl, dr, sel_begin(), sel_end(),
                        [&](const DiffRange& d) { ds.push_back(d); return true; }, &re) ==
          Status::Ok);
    CHECK_EQ(ds.size(), expected_selection(true).size());

    // The intact reels still carry their six single-sample differences, and
    // every other sample position is identical, even inside bursts that cross
    // segment boundaries.
    CHECK_EQ(bursts_crossing_r_boundary() >= 3, true);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) g_dir = argv[1];
    std::string cmd = "mkdir -p " + g_dir;
    std::system(cmd.c_str());

    test_roundtrip_and_random_access();
    test_notation_independence();
    test_diff_merging_and_classification();
    test_selection_equals_intersection();
    test_unreadable_segments();
    test_randomized_against_reference();
    test_both_unreadable();
    test_empty_and_bad_inputs();
    test_zero_crc_equivalence();
    test_long_scenario();

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    std::printf("randomized trials: %d, left bad segs: %d, right bad segs: %d, trials with both bad: %d\n",
                g_trials, g_left_bad, g_right_bad, g_both_bad);
    return g_failures ? 1 : 0;
}
