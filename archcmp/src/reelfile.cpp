// src/reelfile.cpp -- container parsing, per-segment verification, and
// bounded random access to restored samples.
//
// Design notes
// * The container header + directory tile the timeline explicitly; anything
//   outside that (truncated payloads, bad CRCs, unknown markers, count
//   mismatches) is confined to the single affected segment.
// * Verification and decoding both stream the payload block by block with
//   small fixed buffers; a reel of any length costs a constant working set.
// * Random access into a segment needs to find the block containing a
//   position.  A sparse index of one mark per kIndexStride samples is built
//   while verifying, so a per-sample recording (one 5-byte block header plus
//   2 bytes of audio per sample) is seekable without walking millions of
//   headers.  Per-sample records cost 9 bits of index per 65536 samples,
//   which is negligible and bounded.
#include "archcmp/types.h"

#include "crc32.h"
#include "reader.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>

namespace archcmp {

namespace {

constexpr u32 kMagic     = 0x31435241u;  // "ACR1"
constexpr u32 kDirMagic  = 0x31445243u;  // "ACRD" as LE word
constexpr u32 kHeaderBytes = 96;
constexpr u32 kDirPrefix = 12;
constexpr size_t kEntryBytes = 64;
constexpr u8 kBlockLiteral = 1;
constexpr u8 kBlockSilence = 2;
// Sparse seek marks: one mark covers up to kIndexStride samples and costs
// 16 bytes, i.e. at most 256 bytes per 1Mi samples even for 1-sample records.
constexpr u64 kIndexStride = 65536;

u32 rd32(const u8* p) {
    return u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16) | (u32(p[3]) << 24);
}
u64 rd64(const u8* p) { return u64(rd32(p)) | (u64(rd32(p + 4)) << 32); }
i16 rdi16(const u8* p) {
    u16 v = u16(p[0]) | (u16(p[1]) << 8);
    return i16(v);
}

std::string escape_id(const std::string& id) {
    // Tags are padded to 16 bytes with NULs; show the meaningful prefix.
    size_t end = id.size();
    while (end > 0 && id[end - 1] == '\0') --end;
    if (end == 0) return "\\0";
    std::string out;
    for (size_t i = 0; i < end; ++i) {
        unsigned char c = unsigned(id[i]);
        if (c >= 0x20 && c < 0x7F && c != '\\') {
            out.push_back(char(c));
        } else {
            char b[8];
            std::snprintf(b, sizeof b, "\\x%02x", unsigned(c));
            out += b;
        }
    }
    return out;
}

bool little_endian_host() {
    const u16 probe = 1;
    return *reinterpret_cast<const u8*>(&probe) == 1;
}

// CRC over restored samples, serialized LE i16, independent of host order.
void sound_crc_feed(u32& crc, const i16* s, size_t n) {
    u8 buf[1024];
    size_t i = 0;
    while (i < n) {
        size_t take = n - i > sizeof(buf) / 2 ? sizeof(buf) / 2 : n - i;
        if (little_endian_host()) {
            std::memcpy(buf, s + i, take * 2);
        } else {
            for (size_t k = 0; k < take; ++k) {
                u16 v = u16(s[i + k]);
                buf[k * 2] = u8(v);
                buf[k * 2 + 1] = u8(v >> 8);
            }
        }
        crc = crc32_update(crc, buf, take * 2);
        i += take;
    }
}

}  // namespace

const char* status_name(Status s) {
    switch (s) {
    case Status::Ok: return "ok";
    case Status::BadArgument: return "bad-argument";
    case Status::IoError: return "io-error";
    case Status::FormatError: return "format-error";
    }
    return "?";
}

const char* diff_kind_name(DiffKind k) {
    switch (k) {
    case DiffKind::Same: return "same";
    case DiffKind::Different: return "different";
    case DiffKind::OnlyLeftUnreadable: return "only-left-unreadable";
    case DiffKind::OnlyRightUnreadable: return "only-right-unreadable";
    case DiffKind::BothUnreadable: return "both-unreadable";
    }
    return "?";
}

Reel::Reel() : reader_() {}
Reel::~Reel() { close(); }

// ---------------------------------------------------------------------------
// open / close
// ---------------------------------------------------------------------------

Status Reel::open(const std::string& path, std::string* err) {
    close();
    if (err) err->clear();
    path_ = path;

    file_ = std::fopen(path.c_str(), "rb");
    if (!file_) {
        if (err) *err = "cannot open " + path;
        return Status::IoError;
    }
    reader_ = std::make_unique<detail::Reader>(file_);
    lit_reader_ = std::make_unique<detail::Reader>(file_);
    cursor_ = Cursor{};

    struct stat st {};
    if (fstat(fileno(file_), &st) != 0 || st.st_size < 0) {
        if (err) *err = "cannot stat " + path;
        close();
        return Status::IoError;
    }
    u64 file_size = u64(st.st_size);

    auto fail = [&](const char* msg, Status s) {
        if (err) *err = msg;
        close();
        return s;
    };

    if (file_size < kHeaderBytes) return fail("file smaller than header", Status::FormatError);
    u8 hdr[kHeaderBytes];
    if (std::fread(hdr, 1, sizeof hdr, file_) != sizeof hdr)
        return fail("short read of header", Status::IoError);
    if (rd32(hdr) != kMagic) return fail("bad reel magic", Status::FormatError);

    ReelInfo info;
    info.file_bytes      = file_size;
    info.header_bytes    = rd32(hdr + 4);
    info.total_samples   = rd64(hdr + 8);
    info.sample_rate_hz  = rd32(hdr + 16);
    info.channels        = u16(hdr[20] | (u16(hdr[21]) << 8));
    info.bits_per_sample = u16(hdr[22] | (u16(hdr[23]) << 8));
    info.dir_offset      = rd32(hdr + 24);
    info.dir_bytes       = rd32(hdr + 28);
    info.data_offset     = rd64(hdr + 32);
    info.data_bytes      = rd64(hdr + 40);

    if (info.header_bytes != kHeaderBytes) return fail("unexpected header size", Status::FormatError);
    if (info.channels != 1 || info.bits_per_sample != 16)
        return fail("reel must be mono 16-bit", Status::FormatError);
    if (info.total_samples == 0) return fail("empty timeline", Status::FormatError);
    if (info.dir_bytes < kDirPrefix || (info.dir_bytes - kDirPrefix) % kEntryBytes != 0)
        return fail("bad directory size", Status::FormatError);
    if (u64(info.dir_offset) + info.dir_bytes > file_size || u64(info.dir_offset) < kHeaderBytes)
        return fail("directory outside file", Status::FormatError);
    // A truncated data area only costs the affected segment, so it is not a
    // container error; each payload is bounded against the file below.
    if (info.data_offset > file_size ||
        info.data_offset < u64(info.dir_offset) + info.dir_bytes)
        return fail("data area outside file / overlaps directory", Status::FormatError);

    u32 nseg = (info.dir_bytes - kDirPrefix) / u32(kEntryBytes);
    if (nseg == 0) return fail("no segments", Status::FormatError);
    std::vector<u8> dir(info.dir_bytes);
    if (std::fseek(file_, long(info.dir_offset), SEEK_SET) != 0 ||
        std::fread(dir.data(), 1, dir.size(), file_) != dir.size())
        return fail("short read of directory", Status::IoError);
    if (rd32(dir.data()) != kDirMagic || rd32(dir.data() + 4) != info.dir_bytes ||
        rd32(dir.data() + 8) != nseg)
        return fail("bad directory magic/size/count", Status::FormatError);

    info.segments.reserve(nseg);
    for (u32 i = 0; i < nseg; ++i) {
        const u8* e = dir.data() + kDirPrefix + i * kEntryBytes;
        Segment s;
        s.id.assign(reinterpret_cast<const char*>(e), 16);
        s.id_display = escape_id(s.id);
        s.timeline_start = rd64(e + 16);
        s.sample_count   = rd64(e + 24);
        s.file_offset    = rd64(e + 32);
        s.file_bytes     = rd64(e + 40);
        s.payload_crc32  = rd32(e + 48);
        s.flags          = rd32(e + 52);
        s.sound_crc32    = rd32(e + 56);
        info.segments.push_back(std::move(s));
    }

    // The timeline must tile [0,total_samples); entries are in timeline order.
    if (info.segments.front().timeline_start != 0)
        return fail("segment chain does not start at 0", Status::FormatError);
    for (size_t i = 0; i < info.segments.size(); ++i) {
        const Segment& s = info.segments[i];
        if (s.sample_count == 0) return fail("zero-length segment", Status::FormatError);
        if (i && info.segments[i - 1].timeline_end() != s.timeline_start)
            return fail("segment chain gap or overlap", Status::FormatError);
    }
    if (info.segments.back().timeline_end() != info.total_samples)
        return fail("segment chain does not reach total_samples", Status::FormatError);

    info_ = std::move(info);
    problems_.assign(info_.segments.size(), std::string());
    marks_.assign(info_.segments.size(), std::vector<Mark>());

    for (size_t i = 0; i < info_.segments.size(); ++i)
        problems_[i] = verify_payload(i, file_size);
    return Status::Ok;
}

std::string Reel::verify_payload(size_t index, u64 file_size) {
    const Segment& s = info_.segments[index];
    if (s.flags != 0) return "unknown segment marker (flags)";
    if (s.file_bytes < 4) return "payload truncated";
    if (s.file_offset < info_.data_offset ||
        s.file_offset > info_.data_offset + info_.data_bytes ||
        s.file_bytes > info_.data_offset + info_.data_bytes - s.file_offset)
        return "payload outside data area";
    if (s.file_offset + s.file_bytes > file_size) return "payload truncated";
    if (s.sample_count > 0xFFFFFFFFull) return "declared sample count too large";

    detail::Reader rd(file_);
    if (!rd.seek(s.file_offset)) return "seek failed";
    u8 cl[4];
    if (rd.read(cl, 4) != 4) return "payload truncated";
    if (rd32(cl) != s.sample_count) return "sample count disagrees with directory";
    u32 payload_crc = crc32_update(0xFFFFFFFFu, cl, 4);
    u32 sound_crc = 0xFFFFFFFFu;
    u64 consumed = 4;        // bytes of payload consumed
    u64 produced = 0;        // restored samples
    u64 block_off = s.file_offset + 4;   // file offset of the next header

    std::vector<Mark> marks;
    u64 next_mark = 0;       // position for the next sparse mark

    u8 bh[5];
    i16 chunk[32768];

    while (produced < s.sample_count) {
        if (produced >= next_mark) {
            marks.push_back(Mark{produced, block_off});
            next_mark = (produced / kIndexStride + 1) * kIndexStride;
        }
        if (consumed + 5 > s.file_bytes) return "payload truncated in block header";
        if (rd.read(bh, 5) != 5) return "payload truncated in block header";
        payload_crc = crc32_update(payload_crc, bh, 5);
        consumed += 5;
        block_off += 5;
        u8 kind = bh[0];
        u32 n = rd32(bh + 1);
        if (kind != kBlockLiteral && kind != kBlockSilence) return "unknown block marker";
        if (n == 0) return "zero-length block";
        if (n > s.sample_count - produced) return "blocks exceed declared sample count";

        if (kind == kBlockLiteral) {
            u64 need = u64(n) * 2;
            if (consumed + need > s.file_bytes) return "payload truncated in samples";
            consumed += need;
            u64 left = n;
            while (left) {
                size_t take = size_t(left < 32768 ? left : 32768);
                if (rd.read(chunk, take * 2) != take * 2) return "payload truncated in samples";
                const u8* raw = reinterpret_cast<const u8*>(chunk);
                if (!little_endian_host())
                    for (size_t k = 0; k < take; ++k) chunk[k] = rdi16(raw + k * 2);
                payload_crc = crc32_update(payload_crc, raw, take * 2);
                sound_crc = crc32_update(sound_crc, raw, take * 2);
                left -= take;
            }
            block_off += need;
        } else {
            // Silence restores n zero samples, independent of block length.
            sound_crc = crc32_advance_zeros(sound_crc, u64(n) * 2);
        }
        produced += n;
    }
    if (produced != s.sample_count) return "restored sample count disagrees with directory";
    if (consumed != s.file_bytes) return "payload has trailing bytes";
    payload_crc ^= 0xFFFFFFFFu;
    sound_crc ^= 0xFFFFFFFFu;
    if (payload_crc != s.payload_crc32) return "payload CRC mismatch";
    if (sound_crc != s.sound_crc32) return "sound CRC mismatch";
    marks_[index] = std::move(marks);
    return std::string();
}

Status Reel::close() {
    lit_reader_.reset();
    reader_.reset();
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    info_ = ReelInfo{};
    problems_.clear();
    marks_.clear();
    cursor_ = Cursor{};
    return Status::Ok;
}

// ---------------------------------------------------------------------------
// Random access
// ---------------------------------------------------------------------------

size_t Reel::find_segment(u64 pos) const {
    size_t lo = 0, hi = info_.segments.size();
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (info_.segments[mid].timeline_start <= pos) lo = mid; else hi = mid;
    }
    return lo;
}

bool Reel::segment_readable(size_t index) const {
    return index < problems_.size() && problems_[index].empty();
}

const std::string& Reel::segment_problem(size_t index) const {
    static const std::string kNone;
    if (index >= problems_.size()) return kNone;
    return problems_[index];
}

// Anchors the cursor at the first block boundary <= pos_in_seg, using the
// sparse mark table so a per-sample recording is not walked header by header.
//
// Rules: (a) forward walks from the current cursor only within the same
// segment; (b) a cursor that has already decoded past the requested start
// must re-anchor at a mark, because block framing cannot be reversed; (c)
// otherwise, when the caller is jumping (a new query), any valid mark is
// used even if it has already moved past the start.
bool Reel::seek_cursor(size_t index, u64 pos_in_seg, bool jump) const {
    Cursor& c = cursor_;
    if (!jump && c.valid && c.seg == index && c.sample_pos <= pos_in_seg &&
        (pos_in_seg - c.sample_pos <= kIndexStride || marks_[index].empty()))
        return true;   // short forward walk, or a segment with no marks

    const std::vector<Mark>& marks = marks_[index];
    if (marks.empty()) return false;
    size_t lo = 0, hi = marks.size();
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (marks[mid].sample_pos <= pos_in_seg) lo = mid; else hi = mid;
    }
    c.valid = true;
    c.seg = index;
    c.sample_pos = marks[lo].sample_pos;
    c.block_off = marks[lo].block_off;
    c.block_remain = 0;
    c.block_kind = 0;
    (void)index;
    return true;
}

bool Reel::load_block(Cursor& c, const Segment& s) const {
    if (c.block_off + 5 > s.file_offset + s.file_bytes) return false;
    detail::Reader* r = reader_.get();
    if (!r->seek(c.block_off)) return false;
    u8 bh[5];
    if (r->read(bh, 5) != 5) return false;
    c.block_kind = bh[0];
    c.block_remain = rd32(bh + 1);
    c.block_off += 5;
    if (c.block_kind != kBlockLiteral && c.block_kind != kBlockSilence) return false;
    if (c.block_remain == 0) return false;
    if (c.sample_pos + c.block_remain > s.sample_count) return false;
    return true;
}

// Streams restored samples [begin_in_seg, begin_in_seg+count) of a readable
// segment into out.  Advances the cursor; output is always exact and the
// cursor is left at the end of the span.
Status Reel::decode_span(size_t index, u64 begin_in_seg, u64 count, i16* out) const {
    const Segment& s = info_.segments[index];
    if (begin_in_seg > s.sample_count || count > s.sample_count - begin_in_seg)
        return Status::BadArgument;
    if (count == 0) return Status::Ok;

    detail::Reader& rd = *reader_;
    if (!seek_cursor(index, begin_in_seg, false)) {
        // Cursor too far behind: re-anchor at the mark at or below begin.
        if (!seek_cursor(index, begin_in_seg, true)) return Status::FormatError;
    }
    Cursor& c = cursor_;

    // Skip from the cursor to the requested start, block by block.
    u64 skip = begin_in_seg - c.sample_pos;
    while (skip > 0) {
        if (c.block_remain == 0) {
            if (!load_block(c, s)) return Status::FormatError;
        }
        u64 take = skip < u64(c.block_remain) ? skip : u64(c.block_remain);
        if (c.block_kind == kBlockLiteral) c.block_off += take * 2;
        c.sample_pos += take;
        c.block_remain -= u32(take);
        skip -= take;
    }

    size_t written = 0;
    while (written < count) {
        if (c.block_remain == 0) {
            if (!load_block(c, s)) return Status::FormatError;
        }
        u32 take = u32(count - written);
        if (take > c.block_remain) take = c.block_remain;
        if (c.block_kind == kBlockLiteral) {
            if (!rd.seek(c.block_off)) return Status::IoError;
            size_t need = size_t(take) * 2;
            if (little_endian_host()) {
                if (rd.read(out + written, need) != need) return Status::IoError;
            } else {
                u8 tmp[1024];
                size_t got = 0;
                while (got < need) {
                    size_t chunk = need - got > sizeof tmp ? sizeof tmp : need - got;
                    if (rd.read(tmp, chunk) != chunk) return Status::IoError;
                    for (size_t k = 0; k < chunk / 2; ++k)
                        out[written + got / 2 + k] = rdi16(&tmp[k * 2]);
                    got += chunk;
                }
            }
            c.block_off += need;
        } else {
            std::memset(out + written, 0, size_t(take) * 2);
        }
        written += take;
        c.sample_pos += take;
        c.block_remain -= take;
    }
    return Status::Ok;
}

u64 Reel::segment_begin(size_t index) const {
    return index < info_.segments.size() ? info_.segments[index].timeline_start : 0;
}

u64 Reel::segment_end(size_t index) const {
    return index < info_.segments.size() ? info_.segments[index].timeline_end() : 0;
}

Status Reel::seek_segment(size_t index, u64 pos_in_seg) const {
    if (!file_ || index >= info_.segments.size() || !segment_readable(index))
        return Status::BadArgument;
    const Segment& s = info_.segments[index];
    if (pos_in_seg > s.sample_count) return Status::BadArgument;
    if (pos_in_seg == s.sample_count) {
        // Anchor exactly at the end: the cursor is valid but exhausted.
        cursor_.valid = true;
        cursor_.seg = index;
        cursor_.sample_pos = s.sample_count;
        cursor_.block_off = 0;
        cursor_.block_remain = 0;
        cursor_.block_kind = 0;
        return Status::Ok;
    }
    if (!seek_cursor(index, pos_in_seg, true)) return Status::FormatError;
    Cursor& c = cursor_;
    // Skip from the mark to the requested position.
    u64 skip = pos_in_seg - c.sample_pos;
    while (skip > 0) {
        if (c.block_remain == 0) {
            if (!load_block(c, s)) return Status::FormatError;
        }
        u64 take = skip < u64(c.block_remain) ? skip : u64(c.block_remain);
        if (c.block_kind == kBlockLiteral) c.block_off += take * 2;
        c.sample_pos += take;
        c.block_remain -= u32(take);
        skip -= take;
    }
    return Status::Ok;
}

u64 Reel::cursor_pos() const { return cursor_.sample_pos; }

// Reports the block the cursor currently sits in.  When the cursor is at a
// block boundary the header is read lazily.  Unlike a "next" primitive this
// does not advance; the caller advances with consume().
bool Reel::next_block(BlockView* out) const {
    Cursor& c = cursor_;
    if (!c.valid) return false;
    const Segment& s = info_.segments[c.seg];
    if (c.sample_pos >= s.sample_count) return false;
    if (c.block_remain == 0) {
        if (!load_block(c, s)) return false;
    }
    if (out) {
        out->pos = c.sample_pos;
        out->rem = c.block_remain;
        out->kind = c.block_kind;
        out->data_off = c.block_off;
    }
    return true;
}

bool Reel::consume(u64 n) const {
    Cursor& c = cursor_;
    if (!c.valid || n == 0) return n == 0;
    if (n > c.block_remain) return false;
    if (c.block_kind == kBlockLiteral) c.block_off += n * 2;
    c.sample_pos += n;
    c.block_remain -= u32(n);
    return true;
}

Status Reel::read_literal_span(u64 off, u64 count, i16* out, u32* keys,
                               std::string* err) const {
    if (err) err->clear();
    if (!file_ || (count && !out) || !lit_reader_) {
        if (err) *err = "reel not open or null output";
        return Status::BadArgument;
    }
    detail::Reader& rd = *lit_reader_;
    u64 done = 0;
    if (little_endian_host()) {
        // Copy the literal bytes directly into the caller's buffer.
        u8* dst = reinterpret_cast<u8*>(out);
        while (done < count) {
            if (!rd.seek(off + done * 2)) {
                if (err) *err = "seek failed";
                return Status::IoError;
            }
            size_t take = size_t(std::min<u64>(count - done, 1u << 20));
            if (rd.read(dst + done * 2, take * 2) != take * 2) {
                if (err) *err = "short read";
                return Status::IoError;
            }
            done += take;
        }
    } else {
        u8 tmp[1024];
        while (done < count) {
            u64 take = std::min<u64>(count - done, sizeof(tmp) / 2);
            if (!rd.seek(off + done * 2)) {
                if (err) *err = "seek failed";
                return Status::IoError;
            }
            if (rd.read(tmp, take * 2) != take * 2) {
                if (err) *err = "short read";
                return Status::IoError;
            }
            for (u64 k = 0; k < take; ++k) out[done + k] = rdi16(tmp + k * 2);
            done += take;
        }
    }
    if (keys) {
        for (size_t k = 0; k < 16; ++k) keys[k] = 0;
        for (u64 i = 0; i < count; ++i) keys[i & 15] += u32(u16(out[i]));
    }
    return Status::Ok;
}

Status Reel::read_samples(u64 pos, u64 count, i16* out, std::string* err) const {
    if (err) err->clear();
    if (!file_ || !out) {
        if (err) *err = "reel not open or null output";
        return Status::BadArgument;
    }
    if (count == 0) return Status::Ok;
    if (pos >= info_.total_samples || count > info_.total_samples - pos) {
        if (err) *err = "range outside timeline";
        return Status::BadArgument;
    }
    size_t idx = find_segment(pos);
    const Segment& s = info_.segments[idx];
    if (pos + count > s.timeline_end()) {
        if (err) *err = "read crosses a segment; use read_range()";
        return Status::BadArgument;
    }
    if (!segment_readable(idx)) {
        if (err) *err = "segment " + s.id_display + " unreadable: " + problems_[idx];
        return Status::FormatError;
    }
    Status st = decode_span(idx, pos - s.timeline_start, count, out);
    if (st != Status::Ok && err) *err = "payload decode failed";
    return st;
}

Status Reel::read_range(u64 begin, u64 end, i16* out, std::string* err) const {
    if (err) err->clear();
    if (!file_ || !out) {
        if (err) *err = "reel not open or null output";
        return Status::BadArgument;
    }
    if (begin > end || end > info_.total_samples) {
        if (err) *err = "range outside timeline";
        return Status::BadArgument;
    }
    u64 pos = begin;
    size_t idx = 0;
    if (pos < info_.total_samples) idx = find_segment(pos);
    while (pos < end) {
        const Segment& s = info_.segments[idx];
        if (!segment_readable(idx)) {
            if (err) *err = "segment " + s.id_display + " unreadable: " + problems_[idx];
            return Status::FormatError;
        }
        u64 stop = s.timeline_end() < end ? s.timeline_end() : end;
        Status st = decode_span(idx, pos - s.timeline_start, stop - pos, out + (pos - begin));
        if (st != Status::Ok) {
            if (err) *err = "payload decode failed";
            return st;
        }
        pos = stop;
        ++idx;
    }
    return Status::Ok;
}

Status read_segment(const Reel& reel, size_t index, u64 begin_in_seg, u64 count,
                    i16* out, std::string* err) {
    if (err) err->clear();
    if (!reel.file_ || index >= reel.info_.segments.size() || !out) {
        if (err) *err = "bad segment index or null output";
        return Status::BadArgument;
    }
    const Segment& s = reel.info_.segments[index];
    if (!reel.segment_readable(index)) {
        if (err) *err = "segment " + s.id_display + " unreadable: " + reel.segment_problem(index);
        return Status::FormatError;
    }
    Status st = reel.decode_span(index, begin_in_seg, count, out);
    if (st != Status::Ok && err) *err = "payload decode failed";
    return st;
}

Status verify_segment(const Reel& reel, size_t index, std::string* err) {
    if (err) err->clear();
    const ReelInfo& info = reel.info();
    if (index >= info.segments.size()) {
        if (err) *err = "bad segment index";
        return Status::BadArgument;
    }
    if (!reel.segment_readable(index)) {
        if (err) *err = reel.segment_problem(index);
        return Status::FormatError;
    }
    i16 chunk[32768];
    u32 crc = 0xFFFFFFFFu;
    u64 done = 0;
    const u64 total = info.segments[index].sample_count;
    while (done < total) {
        u64 take = total - done > 32768 ? 32768 : total - done;
        Status st = read_segment(reel, index, done, take, chunk, err);
        if (st != Status::Ok) return st;
        sound_crc_feed(crc, chunk, size_t(take));
        done += take;
    }
    crc ^= 0xFFFFFFFFu;
    if (crc != info.segments[index].sound_crc32) {
        if (err) *err = "re-decoded sound CRC mismatch";
        return Status::FormatError;
    }
    return Status::Ok;
}

MemoryModel memory_model(const Reel& left, const Reel& right) {
    MemoryModel m;
    m.window_samples = 32768;
    m.window_bytes_per_reel = 32768 * sizeof(i16);
    m.read_buffer_bytes_per_reel = 4096;
    m.directory_bytes = 0;
    for (const auto& s : left.info().segments) m.directory_bytes += s.id.size() + sizeof(Segment);
    for (const auto& s : right.info().segments) m.directory_bytes += s.id.size() + sizeof(Segment);
    return m;
}

}  // namespace archcmp
