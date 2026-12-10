// archcmp/long_scenario.h -- deterministic long-recording scenario.
//
// One round models a continuous 128 Gi-sample (2^37 samples) recording on each
// of the two reels.  Almost every sample is silence, recorded as silence
// duration blocks; each segment carries only a handful of short literal
// bursts.  The two reels use different, irregular segmentation, and some
// bursts straddle the *other* reel's segment boundary, so comparison must merge
// across boundaries and across unlike notations.
//
// The pair is also small: the two files together stay well under 1 MiB because
// silence costs 5 bytes per block, not per sample.
//
// A handful of single-sample differences are written into the right reel.
// `build_long_reels(damaged=true)` additionally rewrites one directory sound
// CRC, so that segment fails its sound check while every other sample position
// keeps comparing normally.
#pragma once

#include "archcmp/types.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace archcmp {
namespace lng {

constexpr u64 kTotal = 128ull << 30;   // 2^37 samples per reel
constexpr u64 kRate = 44100;
constexpr u64 kFileLimit = 1ull << 20; // each reel file <= 1 MiB
constexpr size_t kSegL = 70;           // segment counts, both <= 256
constexpr size_t kSegR = 100;
constexpr size_t kDamagedSegL = 17;    // left segment whose sound CRC is broken

struct Span {
    u64 begin = 0;
    u64 end = 0;
};

inline u64 mix64(u64 x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

// Irregular boundaries: positive pseudo-random lengths scaled to sum to kTotal.
// The result is strictly increasing, starts at 0 and ends at kTotal.
inline std::vector<u64> make_boundaries(size_t n, u64 seed) {
    std::vector<u64> b;
    b.push_back(0);
    u64 total_w = 0;
    std::vector<u64> w(n - 1);
    for (size_t i = 0; i + 1 < n; ++i) {
        w[i] = (kTotal / n) / 4 + mix64(seed + i * 0x9E3779B97F4A7C15ull) % (kTotal / n);
        total_w += w[i];
    }
    u64 prefix = 0, last = 0;
    for (size_t i = 0; i + 1 < n; ++i) {
        prefix += w[i];
        u64 scaled = u64((static_cast<__uint128_t>(kTotal) * prefix) / total_w);
        if (scaled <= last) scaled = last + 1;
        u64 room = n - 1 - i;   // at least one sample for each later segment
        if (scaled > kTotal - room) scaled = kTotal - room;
        b.push_back(scaled);
        last = scaled;
    }
    b.push_back(kTotal);
    return b;
}

inline const std::vector<u64>& boundaries_l() {
    static const std::vector<u64> v = make_boundaries(kSegL, 0xA1B2C3D4ull);
    return v;
}

inline const std::vector<u64>& boundaries_r() {
    static const std::vector<u64> v = make_boundaries(kSegR, 0x51F00D42ull);
    return v;
}

// Short bursts on the absolute timeline.  About three per left segment, plus a
// few placed exactly across right-reel segment boundaries.
inline std::vector<Span> build_bursts() {
    std::vector<Span> v;
    auto add = [&](u64 begin, u64 len) {
        if (begin + len > kTotal) return;
        for (int tries = 0; tries < 512; ++tries) {
            bool clash = false;
            for (const Span& s : v)
                if (begin < s.end && s.begin < begin + len) { clash = true; break; }
            if (!clash) {
                v.push_back(Span{begin, begin + len});
                return;
            }
            begin += 4096;
            if (begin + len > kTotal) return;
        }
    };
    const std::vector<u64>& bl = boundaries_l();
    for (size_t i = 0; i + 1 < bl.size(); ++i) {
        u64 s = bl[i], e = bl[i + 1], len = e - s;
        add(s + len / 4, 700);
        add(s + len / 2, 900);
        add(s + 3 * len / 4, 500);
    }
    // Bursts that straddle a right-reel boundary: the sound is one continuous
    // event that the right reel must store in two segments.
    const std::vector<u64>& br = boundaries_r();
    const size_t picks[] = {5, 17, 33, 49, 71, 93};
    for (size_t k : picks) {
        if (k > 0 && k + 1 < br.size()) add(br[k] - 350, 700);
    }
    std::sort(v.begin(), v.end(), [](const Span& a, const Span& b) { return a.begin < b.begin; });
    return v;
}

inline const std::vector<Span>& bursts() {
    static const std::vector<Span> v = build_bursts();
    return v;
}

// Isolated single-sample differences written into the right reel.  They sit
// inside left segments other than the damaged one and outside any burst.
inline std::vector<u64> build_diffs() {
    const std::vector<u64>& bl = boundaries_l();
    const std::vector<Span>& bs = bursts();
    const size_t picks[] = {3, 11, 29, 47, 58, 63};
    std::vector<u64> d;
    for (size_t i : picks) {
        u64 cand = bl[i] + (bl[i + 1] - bl[i]) / 3 + 7;
        for (int tries = 0; tries < 512; ++tries) {
            bool clash = false;
            for (const Span& s : bs)
                if (cand >= s.begin && cand < s.end) { clash = true; break; }
            for (u64 e : d)
                if (e == cand) clash = true;
            if (!clash) { d.push_back(cand); break; }
            cand += 1500;
        }
    }
    std::sort(d.begin(), d.end());
    return d;
}

inline const std::vector<u64>& diffs() {
    static const std::vector<u64> v = build_diffs();
    return v;
}

// Right-reel event intervals: bursts plus the one-sample diff points.
inline std::vector<Span> right_events() {
    std::vector<Span> v = bursts();
    for (u64 d : diffs()) v.push_back(Span{d, d + 1});
    std::sort(v.begin(), v.end(), [](const Span& a, const Span& b) { return a.begin < b.begin; });
    return v;
}

inline bool in_burst(u64 t) {
    // Events are sparse; a linear scan over ~220 spans is cheap at build time
    // and only used for literal sample values.
    for (const Span& s : bursts())
        if (t >= s.begin && t < s.end) return true;
    return false;
}

inline i16 burst_value(u64 t) { return ((t / 50) & 1) ? i16(9000) : i16(-9000); }

inline i16 left_sample(u64 t) { return in_burst(t) ? burst_value(t) : i16(0); }

inline i16 right_sample(u64 t) {
    for (u64 d : diffs())
        if (t == d) return i16(left_sample(t) + 1);
    return left_sample(t);
}

// Selection queried by every round: starts just before a known single-sample
// difference and spans many segment boundaries on both reels.
inline u64 sel_begin() {
    const std::vector<u64>& d = diffs();
    return d.size() > 2 && d[2] > 4096 ? d[2] - 4096 : 0;
}

inline u64 sel_end() {
    u64 b = sel_begin();
    u64 span = kTotal / 32;
    return span > kTotal - b ? kTotal : b + span;
}

// The reference result for a whole-reel query.
inline std::vector<DiffRange> expected_whole(bool damaged) {
    std::vector<DiffRange> v;
    const std::vector<u64>& bl = boundaries_l();
    if (damaged)
        v.push_back(DiffRange{DiffKind::OnlyLeftUnreadable, bl[kDamagedSegL],
                              bl[kDamagedSegL + 1]});
    for (u64 d : diffs()) v.push_back(DiffRange{DiffKind::Different, d, d + 1});
    std::sort(v.begin(), v.end(),
              [](const DiffRange& a, const DiffRange& b) { return a.begin < b.begin; });
    return v;
}

inline std::vector<DiffRange> expected_selection(bool damaged) {
    u64 b = sel_begin(), e = sel_end();
    std::vector<DiffRange> out;
    for (const DiffRange& d : expected_whole(damaged)) {
        u64 bb = std::max(d.begin, b), ee = std::min(d.end, e);
        if (bb < ee) out.push_back(DiffRange{d.kind, bb, ee});
    }
    return out;
}

inline size_t bursts_crossing_r_boundary() {
    const std::vector<u64>& br = boundaries_r();
    size_t n = 0;
    for (const Span& s : bursts()) {
        for (size_t k = 1; k + 1 < br.size(); ++k)
            if (s.begin < br[k] && br[k] < s.end) { ++n; break; }
    }
    return n;
}

// Writes <dir>/long_L.acr and <dir>/long_R.acr.  With `damaged`, the left
// reel's directory sound CRC for segment kDamagedSegL is rewritten after the
// payload is complete: the payload CRC still matches, so only the per-segment
// sound check fails and only that segment becomes unreadable.
Status build_long_reels(const std::string& dir, bool damaged, std::string* err = nullptr);

}  // namespace lng
}  // namespace archcmp
