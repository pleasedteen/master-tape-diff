// src/long_scenario.cpp -- builds the 128 Gi-sample demonstration pair.
//
// Every segment is written as: the u32 sample count, then silence duration
// blocks between the short literal bursts.  Silence is capped at 2^20 samples
// per block (five bytes each), and bursts are written as literal blocks.
// This keeps each file far below the 1 MiB budget while still describing
// 2^37 restored samples.
#include "archcmp/long_scenario.h"

#include "archcmp/writer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace archcmp {
namespace lng {

namespace {

constexpr u64 kSilenceChunk = 1u << 20;

std::string seg_id(const char* prefix, size_t i) {
    std::string s = std::string(prefix) + std::to_string(i);
    s.resize(16, '\0');
    return s;
}

// Emits restored audio over [t0,t1) of one segment from a sorted event list.
// Outside the events the sample is zero, so it becomes a silence duration
// block; inside an event it becomes a literal block.  Events are clipped to
// the segment, so a burst that straddles this reel's boundary is stored in two
// segments and still compares as one continuous event.
bool emit_segment(ReelWriter& w, u64 t0, u64 t1, const std::vector<Span>& events,
                  bool right_side, std::string* err) {
    std::vector<i16> buf;
    u64 pos = t0;
    auto silence_to = [&](u64 end) -> bool {
        while (pos < end) {
            u64 n = std::min(end - pos, kSilenceChunk);
            if (w.append_silence(n, err) != Status::Ok) return false;
            pos += n;
        }
        return true;
    };
    for (const Span& e : events) {
        if (e.end <= t0 || e.begin >= t1) continue;
        u64 b = std::max(e.begin, t0), end = std::min(e.end, t1);
        if (b < pos) b = pos;
        if (b > pos && !silence_to(b)) return false;
        if (b < end) {
            buf.resize(static_cast<size_t>(end - b));
            for (u64 k = 0; k < end - b; ++k)
                buf[size_t(k)] = right_side ? right_sample(b + k) : left_sample(b + k);
            if (w.append_literal(buf.data(), end - b, err) != Status::Ok) return false;
            pos = end;
        }
    }
    return silence_to(t1);
}

bool build_one(const std::string& path, const std::vector<u64>& bounds,
               const std::vector<Span>& events, bool right_side, std::string* err) {
    ReelWriter w;
    if (w.create(path, u32(kRate), kTotal, err) != Status::Ok) return false;
    const char* prefix = right_side ? "long-R" : "long-L";
    // File order is the reverse of timeline order, so directory order and
    // payload placement differ.
    for (size_t k = bounds.size() - 1; k-- > 0;) {
        size_t i = k;
        if (w.begin_segment(seg_id(prefix, i), bounds[i], bounds[i + 1] - bounds[i], err) !=
            Status::Ok)
            return false;
        if (!emit_segment(w, bounds[i], bounds[i + 1], events, right_side, err)) return false;
        if (w.end_segment(err) != Status::Ok) return false;
    }
    return w.finish(err) == Status::Ok;
}

// Rewrites the directory's sound CRC for one segment of an existing reel.  The
// directory sits at byte 96; entry e starts at 108 + 64*e, and its sound CRC
// field is at +56.  The payload CRC is left intact so the failure is caught by
// the restored-sound check rather than the raw-bytes check.
bool break_sound_crc(const std::string& path, size_t entry, std::string* err) {
    std::FILE* f = std::fopen(path.c_str(), "r+b");
    if (!f) {
        if (err) *err = "cannot reopen " + path;
        return false;
    }
    u8 hdr[32];
    if (std::fseek(f, 0, SEEK_SET) != 0 || std::fread(hdr, 1, sizeof hdr, f) != sizeof hdr) {
        std::fclose(f);
        if (err) *err = "cannot read directory offset";
        return false;
    }
    u32 dir_off = u32(hdr[24]) | (u32(hdr[25]) << 8) | (u32(hdr[26]) << 16) | (u32(hdr[27]) << 24);
    u64 off = u64(dir_off) + 12 + 64 * u64(entry) + 56;
    u8 raw[4] = {0, 0, 0, 0};
    if (std::fseek(f, long(off), SEEK_SET) != 0 || std::fread(raw, 1, 4, f) != 4) {
        std::fclose(f);
        if (err) *err = "cannot read sound CRC";
        return false;
    }
    // Flip one bit; the reel's stored sound CRC no longer matches.
    raw[0] ^= 0x01;
    if (std::fseek(f, long(off), SEEK_SET) != 0 || std::fwrite(raw, 1, 4, f) != 4) {
        std::fclose(f);
        if (err) *err = "cannot rewrite sound CRC";
        return false;
    }
    std::fclose(f);
    return true;
}

}  // namespace

Status build_long_reels(const std::string& dir, bool damaged, std::string* err) {
    if (err) err->clear();
    std::string lp = dir + "/long_L.acr";
    std::string rp = dir + "/long_R.acr";
    const std::vector<Span> levents = bursts();
    const std::vector<Span> revents = right_events();
    if (!build_one(lp, boundaries_l(), levents, false, err)) return Status::IoError;
    if (!build_one(rp, boundaries_r(), revents, true, err)) return Status::IoError;
    if (damaged) {
        if (!break_sound_crc(lp, kDamagedSegL, err)) return Status::IoError;
        std::printf("left segment %zu: sound CRC corrupted in the directory\n", kDamagedSegL);
    }
    return Status::Ok;
}

}  // namespace lng
}  // namespace archcmp
