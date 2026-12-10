// src/writer.cpp -- streaming reel writer (O(1) memory, two passes over disk).
#include "archcmp/writer.h"

#include "crc32.h"

#include <algorithm>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace archcmp {

namespace {
constexpr u32 kMagic = 0x31435241u;
constexpr u32 kDirMagic = 0x31445243u;
constexpr u32 kHeaderBytes = 96;
constexpr u32 kDirPrefix = 12;
constexpr size_t kEntryBytes = 64;

void wr32(u8* p, u32 v) {
    p[0] = u8(v); p[1] = u8(v >> 8); p[2] = u8(v >> 16); p[3] = u8(v >> 24);
}
void wr64(u8* p, u64 v) {
    wr32(p, u32(v));
    wr32(p + 4, u32(v >> 32));
}
}  // namespace

ReelWriter::~ReelWriter() {
    if (spool_) abort();
}

Status ReelWriter::create(const std::string& path, u32 sample_rate_hz, u64 total_samples,
                          std::string* err) {
    if (err) err->clear();
    abort();
    if (total_samples == 0) {
        if (err) *err = "total_samples must be > 0";
        return Status::BadArgument;
    }
    path_ = path;
    spool_path_ = path + ".spool";
    spool_ = std::fopen(spool_path_.c_str(), "w+b");  // read back at finish
    if (!spool_) {
        if (err) *err = "cannot create spool file";
        return Status::IoError;
    }
    total_samples_ = total_samples;
    rate_ = sample_rate_hz;
    segs_.clear();
    seg_open_ = false;
    return Status::Ok;
}

Status ReelWriter::write_bytes(const u8* p, size_t n) {
    if (std::fwrite(p, 1, n, spool_) != n) return Status::IoError;
    cur_payload_crc_ = crc32_update(cur_payload_crc_, p, n);
    return Status::Ok;
}

Status ReelWriter::write_block_header(u8 kind, u32 n) {
    u8 bh[5];
    bh[0] = kind;
    wr32(bh + 1, n);
    Status st = write_bytes(bh, 5);
    cur_bytes_ += 5;
    return st;
}

Status ReelWriter::begin_segment(const std::string& id16, u64 timeline_start,
                                 u64 sample_count, std::string* err) {
    if (err) err->clear();
    if (!spool_ || seg_open_) {
        if (err) *err = "writer not ready or a segment is open";
        return Status::BadArgument;
    }
    if (id16.size() != 16) {
        if (err) *err = "segment id must be exactly 16 bytes";
        return Status::BadArgument;
    }
    if (sample_count == 0) {
        if (err) *err = "segment sample_count must be > 0";
        return Status::BadArgument;
    }
    if (timeline_start > total_samples_ || sample_count > total_samples_ - timeline_start) {
        if (err) *err = "segment outside timeline";
        return Status::BadArgument;
    }
    cur_ = SegRec{};
    cur_.id = id16;
    cur_.t0 = timeline_start;
    cur_.count = sample_count;
    cur_bytes_ = 0;
    cur_produced_ = 0;
    cur_payload_crc_ = 0xFFFFFFFFu;
    cur_sound_crc_ = 0xFFFFFFFFu;
    seg_open_ = true;
    // Payload begins with the u32 restored sample count.
    u8 cl[4];
    wr32(cl, u32(sample_count));
    if (write_bytes(cl, 4) != Status::Ok) {
        if (err) *err = "spool write failed";
        return Status::IoError;
    }
    cur_bytes_ = 4;
    return Status::Ok;
}

Status ReelWriter::append_literal(const i16* samples, u64 n, std::string* err) {
    if (err) err->clear();
    if (!seg_open_ || !samples || n == 0) {
        if (err) *err = "no open segment or empty block";
        return Status::BadArgument;
    }
    if (n > cur_.count - cur_produced_ || n > 0xFFFFFFFFull) {
        if (err) *err = "block exceeds segment remainder";
        return Status::BadArgument;
    }
    if (scratch_.empty()) scratch_.resize(65536);
    u64 left = n;
    const i16* p = samples;
    while (left) {
        u32 take = u32(left < 32768 ? left : 32768);
        Status st = write_block_header(1, take);
        if (st != Status::Ok) {
            if (err) *err = "spool write failed";
            return st;
        }
        u8* le = scratch_.data();
        for (u32 k = 0; k < take; ++k) {
            u16 v = u16(p[k]);
            le[k * 2] = u8(v);
            le[k * 2 + 1] = u8(v >> 8);
        }
        size_t bytes = size_t(take) * 2;
        st = write_bytes(le, bytes);
        if (st != Status::Ok) {
            if (err) *err = "spool write failed";
            return st;
        }
        cur_bytes_ += bytes;
        cur_sound_crc_ = crc32_update(cur_sound_crc_, le, bytes);
        cur_produced_ += take;
        p += take;
        left -= take;
    }
    return Status::Ok;
}

Status ReelWriter::append_silence(u64 n, std::string* err) {
    if (err) err->clear();
    if (!seg_open_ || n == 0) {
        if (err) *err = "no open segment or empty block";
        return Status::BadArgument;
    }
    if (n > cur_.count - cur_produced_ || n > 0xFFFFFFFFull) {
        if (err) *err = "block exceeds segment remainder";
        return Status::BadArgument;
    }
    Status st = write_block_header(2, u32(n));
    if (st != Status::Ok) {
        if (err) *err = "spool write failed";
        return st;
    }
    // Silence contributes n * 2 zero bytes to the restored-sound CRC.
    u8 zeros[1024] = {0};
    u64 left = n * 2;
    while (left) {
        size_t take = size_t(left < sizeof zeros ? left : sizeof zeros);
        cur_sound_crc_ = crc32_update(cur_sound_crc_, zeros, take);
        left -= take;
    }
    cur_produced_ += n;
    return Status::Ok;
}

Status ReelWriter::end_segment(std::string* err) {
    if (err) err->clear();
    if (!seg_open_) {
        if (err) *err = "no open segment";
        return Status::BadArgument;
    }
    if (cur_produced_ != cur_.count) {
        if (err) *err = "segment produced " + std::to_string(cur_produced_) +
                        " samples, directory says " + std::to_string(cur_.count);
        return Status::FormatError;
    }
    cur_.bytes = cur_bytes_;
    cur_.rel_off = 0;  // filled in at finish from spool position bookkeeping
    cur_.payload_crc = cur_payload_crc_ ^ 0xFFFFFFFFu;
    cur_.sound_crc = cur_sound_crc_ ^ 0xFFFFFFFFu;
    // Relative spool offset: sum of previous segment byte counts.
    for (const auto& s : segs_) cur_.rel_off += s.bytes;
    segs_.push_back(cur_);
    seg_open_ = false;
    return Status::Ok;
}

Status ReelWriter::finish(std::string* err) {
    if (err) err->clear();
    if (!spool_ || seg_open_) {
        if (err) *err = "writer not ready or a segment is open";
        return Status::BadArgument;
    }
    if (std::fflush(spool_) != 0) {
        if (err) *err = "spool flush failed";
        return Status::IoError;
    }
    // Timeline must tile [0,total_samples).  Entries are sorted by timeline
    // for the directory; file order may differ.
    std::vector<const SegRec*> order;
    order.reserve(segs_.size());
    for (const auto& s : segs_) order.push_back(&s);
    std::sort(order.begin(), order.end(),
              [](const SegRec* a, const SegRec* b) { return a->t0 < b->t0; });
    u64 expect = 0;
    for (const SegRec* s : order) {
        if (s->t0 != expect) {
            if (err) *err = "timeline is not contiguous at " + std::to_string(expect);
            return Status::FormatError;
        }
        expect += s->count;
    }
    if (expect != total_samples_) {
        if (err) *err = "timeline ends at " + std::to_string(expect) + ", total is " +
                        std::to_string(total_samples_);
        return Status::FormatError;
    }

    u32 dir_bytes = u32(kDirPrefix + kEntryBytes * segs_.size());
    u64 data_offset = u64(kHeaderBytes) + dir_bytes;

    // Assign absolute payload offsets in spool order (payload bytes are
    // physically contiguous in the order segments were closed).
    u64 rel = 0;
    for (auto& s : segs_) {
        s.rel_off = rel;
        rel += s.bytes;
    }

    std::FILE* out = std::fopen(path_.c_str(), "wb");
    if (!out) {
        if (err) *err = "cannot create output file";
        return Status::IoError;
    }
    auto fail_close = [&](const char* msg) {
        if (err) *err = msg;
        std::fclose(out);
        abort();
        return Status::IoError;
    };

    u8 hdr[kHeaderBytes] = {0};
    wr32(hdr, kMagic);
    wr32(hdr + 4, kHeaderBytes);
    wr64(hdr + 8, total_samples_);
    wr32(hdr + 16, rate_);
    hdr[20] = 1;  // channels
    hdr[22] = 16; // bits
    wr32(hdr + 24, u32(kHeaderBytes));
    wr32(hdr + 28, dir_bytes);
    wr64(hdr + 32, data_offset);
    wr64(hdr + 40, rel);
    if (std::fwrite(hdr, 1, sizeof hdr, out) != sizeof hdr)
        return fail_close("header write failed");

    std::vector<u8> dir(dir_bytes, 0);
    wr32(dir.data(), kDirMagic);
    wr32(dir.data() + 4, dir_bytes);
    wr32(dir.data() + 8, u32(order.size()));
    for (size_t i = 0; i < order.size(); ++i) {
        const SegRec* s = order[i];
        u8* e = dir.data() + kDirPrefix + i * kEntryBytes;
        std::memcpy(e, s->id.data(), 16);
        wr64(e + 16, s->t0);
        wr64(e + 24, s->count);
        wr64(e + 32, data_offset + s->rel_off);
        wr64(e + 40, s->bytes);
        wr32(e + 48, s->payload_crc);
        wr32(e + 52, 0);
        wr32(e + 56, s->sound_crc);
    }
    if (std::fwrite(dir.data(), 1, dir.size(), out) != dir.size())
        return fail_close("directory write failed");

    // Copy spooled payloads into the output.
    if (std::fseek(spool_, 0, SEEK_SET) != 0) return fail_close("spool seek failed");
    std::vector<u8> buf(1 << 20);
    u64 total = rel;
    while (total) {
        size_t take = size_t(total < buf.size() ? total : buf.size());
        if (std::fread(buf.data(), 1, take, spool_) != take)
            return fail_close("spool read failed");
        if (std::fwrite(buf.data(), 1, take, out) != take)
            return fail_close("payload write failed");
        total -= take;
    }
    if (std::fclose(out) != 0) {
        if (err) *err = "close failed";
        abort();
        return Status::IoError;
    }
    out = nullptr;

    std::fclose(spool_);
    spool_ = nullptr;
    std::remove(spool_path_.c_str());
    return Status::Ok;
}

void ReelWriter::abort() {
    if (spool_) {
        std::fclose(spool_);
        spool_ = nullptr;
    }
    if (!spool_path_.empty()) {
        std::remove(spool_path_.c_str());
    }
    if (!path_.empty()) std::remove(path_.c_str());
    segs_.clear();
    seg_open_ = false;
}

}  // namespace archcmp
