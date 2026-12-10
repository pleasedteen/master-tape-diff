// archcmp/demo_scenario.h -- deterministic audio and segmentation of the
// replay demonstration.
//
// Two transcriptions of the same 32 Mi-sample master, same rate and length,
// with different segmentation, notation and file order.  The left reel's
// segment "B" [4 Mi, 12 Mi) is written as one literal block per sample:
// 8 Mi samples * (5-byte block header + 2 bytes) = 56 MiB of sample data.
//
// Both rounds compare this same pair.  Round 1 uses the reels as built.
// Round 2 overwrites the tail of B's payload in the left reel, which makes
// exactly that segment unreadable; every other segment still compares.
//
// Audio is a 16-bit square-wave burst pattern.  The right transcription
// intentionally differs at three known places, one of them inside B.
#pragma once

#include <cstdint>

namespace archcmp {
namespace demo {

using u64 = std::uint64_t;

constexpr u64 kMi = 1u << 20;             // 1 Mi samples
constexpr u64 kRate = 44100;
constexpr u64 kTotal = 32 * kMi;          // timeline length of both reels
constexpr u64 kPerSampleBegin = 4 * kMi;  // segment B
constexpr u64 kPerSampleEnd = 12 * kMi;
constexpr u64 kPerSampleCount = kPerSampleEnd - kPerSampleBegin;

// Selection used by the replay command (half-open).
constexpr u64 kSelBegin = 5 * kMi;
constexpr u64 kSelEnd = 13 * kMi;

// Differences written into the right transcription.
constexpr u64 kDiffInB = kPerSampleBegin + 6 * kMi + 100;  // inside B
constexpr u64 kDiffLenInB = 2000;
constexpr u64 kDiffOut1 = 14 * kMi + 300;                  // outside B
constexpr u64 kDiffLenOut1 = 4000;
constexpr u64 kDiffOut2 = 21 * kMi + 500;
constexpr u64 kDiffLenOut2 = 1000;

// Bytes overwritten at the end of B's payload in round 2.
constexpr u64 kTailDamageBytes = 3 * kMi;

// Square wave sounding on [begin, begin+len); silent elsewhere.
struct Burst { u64 begin, len; };
constexpr Burst kBursts[] = {
    {0, 2 * kRate},
    {4 * kMi + 300000, 3 * kRate},
    {8 * kMi + 250000, 2 * kRate},
    {12 * kMi + 500000, 2 * kRate},
    {18 * kMi + 700000, 3 * kRate},
    {24 * kMi + 900000, 2 * kRate},
    {28 * kMi, 2 * kRate},
};

inline bool in_burst(u64 t) {
    for (const Burst& b : kBursts)
        if (t >= b.begin && t < b.begin + b.len) return true;
    return false;
}

inline std::int16_t burst_value(u64 t) {
    return ((t / 100) & 1) ? 8000 : -8000;
}

// Left transcription: the master as heard.
inline std::int16_t left_sample(u64 t) {
    return in_burst(t) ? burst_value(t) : 0;
}

// Right transcription: same master, with three altered stretches.
inline std::int16_t right_sample(u64 t) {
    struct Region { u64 begin, len; };
    static const Region kAltered[] = {
        {kDiffInB, kDiffLenInB}, {kDiffOut1, kDiffLenOut1}, {kDiffOut2, kDiffLenOut2},
    };
    for (const Region& r : kAltered)
        if (t >= r.begin && t < r.begin + r.len)
            return std::int16_t(left_sample(t) ^ 0x5A5A);
    return left_sample(t);
}

}  // namespace demo
}  // namespace archcmp
