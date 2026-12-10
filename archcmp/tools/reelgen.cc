// tools/reelgen.cc -- builds the demo reels.
//
// Usage: reelgen <outdir> [--damaged <path>]
//
// Writes <outdir>/reel_L.acr and <outdir>/reel_R.acr, plus an optional
// damaged copy of the left reel.  Peak memory stays a few MiB: the writer
// streams payloads through a spool file.
//
// Left reel, timeline segmentation A1|A2|B|A3, FILE order A3,A1,A2,B:
//   A1 [0,1Mi)       durations + literal
//   A2 [1Mi,4Mi)     literal, 64K blocks
//   B  [4Mi,12Mi)    one literal block PER SAMPLE -> 8Mi * 7 = 56 MiB
//   A3 [12Mi,32Mi)   durations + literal
//
// Right reel, different segmentation R1|R2|R3|R4, FILE order R2,R3,R1,R4,
// and different notation: long silence runs vs literal runs in other places.
//
// Both reels carry the same master audio except at three documented spots.
#include "archcmp/writer.h"
#include "archcmp/demo_scenario.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace archcmp;
using namespace archcmp::demo;

namespace {

constexpr u64 kUniformSilenceCap = 4u << 20;  // one record up to 4 Mi samples
constexpr u64 kLiteralBlock = 4096;

std::string seg_id(const char* tag) {
    std::string s(16, '\0');
    std::memcpy(s.data(), tag, std::min<size_t>(std::strlen(tag), 16));
    return s;
}

// Emits audio [t0,t1) from fn.  Zero stretches become silence duration
// records capped at silence_cap; non-zero stretches become literal blocks of
// at most lit_block samples.  lit_block == 1 gives one record per sample.
template <class Fn>
bool emit(ReelWriter& w, u64 t0, u64 t1, u64 lit_block, u64 silence_cap, Fn fn,
          std::string* err) {
    std::vector<i16> buf(size_t(std::min<u64>(lit_block, 1u << 16)));
    u64 t = t0;
    while (t < t1) {
        bool silent = fn(t) == 0;
        u64 run = 1;
        if (silent) {
            while (t + run < t1 && fn(t + run) == 0) ++run;
            u64 left = run;
            while (left) {
                u64 n = std::min(left, silence_cap);
                if (w.append_silence(n, err) != Status::Ok) return false;
                left -= n;
            }
        } else {
            while (t + run < t1 && fn(t + run) != 0) ++run;
            u64 left = run;
            while (left) {
                u64 n = std::min(left, lit_block);
                for (u64 k = 0; k < n; ++k) buf[size_t(k)] = fn(t + run - left + k);
                if (w.append_literal(buf.data(), n, err) != Status::Ok) return false;
                left -= n;
            }
        }
        t += run;
    }
    return true;
}

bool build_left(const std::string& path, std::string* err) {
    ReelWriter w;
    if (w.create(path, u32(kRate), kTotal, err) != Status::Ok) return false;

    // File order deliberately reversed relative to the timeline.
    if (w.begin_segment(seg_id("left-A3"), 12 * kMi, 20 * kMi, err) != Status::Ok) return false;
    if (!emit(w, 12 * kMi, 32 * kMi, 8192, kUniformSilenceCap, left_sample, err)) return false;
    if (w.end_segment(err) != Status::Ok) return false;

    if (w.begin_segment(seg_id("left-A1"), 0, kMi, err) != Status::Ok) return false;
    if (!emit(w, 0, kMi, 4096, 1 * kMi / 2, left_sample, err)) return false;
    if (w.end_segment(err) != Status::Ok) return false;

    if (w.begin_segment(seg_id("left-A2"), kMi, 3 * kMi, err) != Status::Ok) return false;
    if (!emit(w, kMi, 4 * kMi, 65536, kUniformSilenceCap, left_sample, err)) return false;
    if (w.end_segment(err) != Status::Ok) return false;

    // The 56 MiB per-sample recording.
    if (w.begin_segment(seg_id("left-B"), kPerSampleBegin, kPerSampleCount, err) != Status::Ok)
        return false;
    {
        std::vector<i16> one(1);
        for (u64 t = kPerSampleBegin; t < kPerSampleEnd; ++t) {
            one[0] = left_sample(t);
            if (w.append_literal(one.data(), 1, err) != Status::Ok) return false;
        }
    }
    if (w.end_segment(err) != Status::Ok) return false;

    return w.finish(err) == Status::Ok;
}

bool build_right(const std::string& path, std::string* err) {
    ReelWriter w;
    if (w.create(path, u32(kRate), kTotal, err) != Status::Ok) return false;

    // Different segmentation and a different file order (R2,R3,R1,R4).
    if (w.begin_segment(seg_id("right-R2"), 3 * kMi, 4 * kMi, err) != Status::Ok) return false;
    if (!emit(w, 3 * kMi, 7 * kMi, 16384, 2 * kMi, right_sample, err)) return false;
    if (w.end_segment(err) != Status::Ok) return false;

    if (w.begin_segment(seg_id("right-R3"), 7 * kMi, 13 * kMi, err) != Status::Ok) return false;
    if (!emit(w, 7 * kMi, 20 * kMi, 2048, 8 * kMi, right_sample, err)) return false;
    if (w.end_segment(err) != Status::Ok) return false;

    if (w.begin_segment(seg_id("right-R1"), 0, 3 * kMi, err) != Status::Ok) return false;
    if (!emit(w, 0, 3 * kMi, 1, 3 * kMi, right_sample, err)) return false;  // per-sample here
    if (w.end_segment(err) != Status::Ok) return false;

    if (w.begin_segment(seg_id("right-R4"), 20 * kMi, 12 * kMi, err) != Status::Ok) return false;
    if (!emit(w, 20 * kMi, 32 * kMi, 4096, kUniformSilenceCap, right_sample, err)) return false;
    if (w.end_segment(err) != Status::Ok) return false;

    return w.finish(err) == Status::Ok;
}

bool make_damaged(const std::string& src, const std::string& dst, std::string* err) {
    Reel probe;
    Status st = probe.open(src, err);
    if (st != Status::Ok) return false;
    size_t bidx = 0;
    bool found = false;
    for (size_t i = 0; i < probe.info().segments.size(); ++i)
        if (probe.info().segments[i].id.compare(0, 6, "left-B") == 0) { bidx = i; found = true; }
    if (!found) { if (err) *err = "no left-B segment"; return false; }
    const Segment b = probe.info().segments[bidx];
    probe.close();

    // Copy the reel byte for byte, then overwrite the tail of B's payload.
    // The directory is untouched, so its file range and CRCs now disagree
    // with the data: B becomes unreadable, every other segment stays valid.
    std::FILE* in = std::fopen(src.c_str(), "rb");
    if (!in) { if (err) *err = "open source"; return false; }
    std::FILE* out = std::fopen(dst.c_str(), "wb");
    if (!out) { std::fclose(in); if (err) *err = "open destination"; return false; }
    std::vector<u8> buf(1 << 20);
    size_t n;
    while ((n = std::fread(buf.data(), 1, buf.size(), in)) > 0)
        if (std::fwrite(buf.data(), 1, n, out) != n) {
            std::fclose(in); std::fclose(out);
            if (err) *err = "copy failed";
            return false;
        }
    std::fclose(in);

    u64 tail = std::min<u64>(kTailDamageBytes, b.file_bytes - 8);
    u64 off = b.file_offset + b.file_bytes - tail;
    if (std::fseek(out, long(off), SEEK_SET) != 0) {
        std::fclose(out);
        if (err) *err = "seek failed";
        return false;
    }
    for (size_t i = 0; i < buf.size(); ++i) buf[i] = u8(0xA5 ^ (i * 31));
    u64 left = tail;
    while (left) {
        size_t take = size_t(std::min<u64>(left, buf.size()));
        if (std::fwrite(buf.data(), 1, take, out) != take) {
            std::fclose(out);
            if (err) *err = "damage write failed";
            return false;
        }
        left -= take;
    }
    std::fclose(out);
    std::printf("damaged %llu bytes at the tail of left-B (file offset %llu)\n",
                (unsigned long long)tail, (unsigned long long)off);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <outdir> [--damaged <path>]\n", argv[0]);
        return 2;
    }
    std::string dir = argv[1];
    std::string damaged_path;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--damaged") && i + 1 < argc) damaged_path = argv[++i];
        else { std::fprintf(stderr, "bad arg %s\n", argv[i]); return 2; }
    }
    std::string lpath = dir + "/reel_L.acr";
    std::string rpath = dir + "/reel_R.acr";
    std::string err;

    std::fprintf(stderr, "writing %s ...\n", lpath.c_str());
    if (!build_left(lpath, &err)) {
        std::fprintf(stderr, "left reel: %s\n", err.c_str());
        return 1;
    }
    std::fprintf(stderr, "writing %s ...\n", rpath.c_str());
    if (!build_right(rpath, &err)) {
        std::fprintf(stderr, "right reel: %s\n", err.c_str());
        return 1;
    }
    if (!damaged_path.empty()) {
        if (!make_damaged(lpath, damaged_path, &err)) {
            std::fprintf(stderr, "damaged copy: %s\n", err.c_str());
            return 1;
        }
    }
    return 0;
}
