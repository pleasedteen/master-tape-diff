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
#include "archcmp/archive.h"

#include "crc32.h"
#include "reader.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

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

constexpr size_t kArchiveIoBlock = 65536;

// Verifies one archive member against its manifest length and CRC.  A size
// disagreement (truncation or extension) is reported before CRC.
bool check_archive_member(const std::string& path, u64 expect_bytes, u32 expect_crc,
                          u64& actual_size, u32& actual_crc, std::string& reason) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        reason = "missing file";
        return false;
    }
    actual_size = u64(st.st_size);
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        reason = "cannot open file";
        return false;
    }
    std::vector<u8> buf(kArchiveIoBlock);
    u32 crc = 0xFFFFFFFFu;
    size_t got;
    while ((got = std::fread(buf.data(), 1, buf.size(), f)) > 0)
        crc = crc32_update(crc, buf.data(), got);
    bool read_err = std::ferror(f) != 0;
    std::fclose(f);
    actual_crc = crc ^ 0xFFFFFFFFu;
    if (read_err) {
        reason = "read error";
        return false;
    }
    if (actual_size != expect_bytes) {
        reason = "length " + std::to_string(actual_size) + " != manifest " +
                 std::to_string(expect_bytes) + " (truncated or extended)";
        return false;
    }
    if (actual_crc != expect_crc) {
        reason = "CRC32 mismatch (payload checksum failed)";
        return false;
    }
    reason.clear();
    return true;
}

// Reconstructs piece `bad` (its expected byte length) by XOR of the parity
// shard and every verified good piece, streaming in fixed blocks.  The parity
// equation uses implicit zero padding for pieces shorter than the block span.
// Writes the reconstructed bytes to `out` (rewound/closed by caller).
bool xor_reconstruct_piece(const ArchiveManifest& man, size_t bad,
                           const std::vector<std::FILE*>& good, std::FILE* parity,
                           std::FILE* out) {
    std::vector<u8> acc(kArchiveIoBlock), blk(kArchiveIoBlock);
    const u64 want_total = man.pieces[bad].bytes;
    u64 off = 0;
    while (off < want_total) {
        size_t want = size_t(std::min<u64>(kArchiveIoBlock, want_total - off));
        std::memset(acc.data(), 0, want);
        if (std::fseek(parity, long(off), SEEK_SET) != 0) return false;
        if (std::fread(acc.data(), 1, want, parity) != want) return false;
        for (size_t j = 0; j < man.pieces.size(); ++j) {
            if (j == bad || !good[j]) continue;
            u64 lb = man.pieces[j].bytes;
            if (off >= lb) continue;  // shorter piece contributes zero here
            size_t avail = size_t(std::min<u64>(want, lb - off));
            if (std::fseek(good[j], long(off), SEEK_SET) != 0) return false;
            if (std::fread(blk.data(), 1, avail, good[j]) != avail) return false;
            for (size_t k = 0; k < avail; ++k) acc[k] ^= blk[k];
        }
        if (std::fwrite(acc.data(), 1, want, out) != want) return false;
        off += want;
    }
    return std::fflush(out) == 0;
}

// Streams the CRC and size of an open FILE from its current start.
bool crc_of_open_file(std::FILE* f, u64& size_out, u32& crc_out) {
    if (std::fseek(f, 0, SEEK_SET) != 0) return false;
    std::vector<u8> buf(kArchiveIoBlock);
    u32 crc = 0xFFFFFFFFu;
    u64 n = 0;
    size_t got;
    while ((got = std::fread(buf.data(), 1, buf.size(), f)) > 0) {
        crc = crc32_update(crc, buf.data(), got);
        n += got;
    }
    if (std::ferror(f)) return false;
    size_out = n;
    crc_out = crc ^ 0xFFFFFFFFu;
    return true;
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
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        if (err) *err = "cannot open " + path;
        return Status::IoError;
    }
    if (S_ISDIR(st.st_mode)) return open_archive(path, err);
    return open_acr_file(path, err);
}

Status Reel::open_acr_file(const std::string& path, std::string* err) {
    path_ = path;

    file_ = std::fopen(path.c_str(), "rb");
    if (!file_) {
        if (err) *err = "cannot open " + path;
        return Status::IoError;
    }
    reader_ = std::make_unique<detail::Reader>(file_);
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
    u8 zeros[1024] = {0};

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
            u64 left = u64(n) * 2;
            while (left) {
                size_t take = size_t(left < sizeof zeros ? left : sizeof zeros);
                sound_crc = crc32_update(sound_crc, zeros, take);
                left -= take;
            }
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
    reader_.reset();
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    for (RawPiece& rp : raw_pieces_)
        if (rp.f) std::fclose(rp.f);
    raw_pieces_.clear();
    archive_mode_ = false;
    info_ = ReelInfo{};
    problems_.clear();
    marks_.clear();
    cursor_ = Cursor{};
    path_.clear();
    return Status::Ok;
}

// ---------------------------------------------------------------------------
// Split-file archive (ARCM) open with single-piece XOR recovery
// ---------------------------------------------------------------------------

Status Reel::open_archive(const std::string& dir, std::string* err) {
    path_ = dir;
    ArchiveManifest man;
    Status st = read_archive_manifest(dir, man, err);
    if (st != Status::Ok) {
        close();
        return st;
    }

    ReelInfo info;
    info.file_bytes = 0;
    info.total_samples = man.total_samples;
    info.sample_rate_hz = man.sample_rate_hz;
    info.channels = man.channels;
    info.bits_per_sample = man.bits_per_sample;
    info.header_bytes = 0;
    info.dir_offset = 0;
    info.dir_bytes = 0;
    info.data_offset = 0;
    info.data_bytes = 0;

    const size_t n = man.pieces.size();
    info.segments.reserve(n);
    u64 chain = 0;
    for (size_t i = 0; i < n; ++i) {
        const ArchiveManifest::Piece& p = man.pieces[i];
        if (p.timeline_start != chain) {
            if (err) *err = "archive piece chain gap at piece " + std::to_string(i);
            close();
            return Status::FormatError;
        }
        chain += p.sample_count;
        Segment s;
        s.id.assign(p.id.data(), p.id.size());
        s.id_display = escape_id(s.id);
        s.timeline_start = p.timeline_start;
        s.sample_count = p.sample_count;
        s.file_offset = 0;
        s.file_bytes = p.bytes;
        s.payload_crc32 = p.crc32;
        s.sound_crc32 = p.crc32;  // raw LE i16 IS the restored sample stream
        s.flags = 0;
        s.archive_raw = true;
        s.archive_name = p.name;
        info.data_bytes += p.bytes;
        info.segments.push_back(std::move(s));
    }
    if (chain != man.total_samples) {
        if (err) *err = "archive chain does not reach total_samples";
        close();
        return Status::FormatError;
    }

    // Total bytes of the delivered set (pieces + parity + manifest) for info.
    for (const ArchiveManifest::Piece& p : man.pieces) {
        struct stat ps {};
        if (::stat((dir + "/" + p.name).c_str(), &ps) == 0) info.file_bytes += u64(ps.st_size);
    }
    {
        struct stat ps {};
        if (::stat((dir + "/" + man.parity_name).c_str(), &ps) == 0)
            info.file_bytes += u64(ps.st_size);
        if (::stat((dir + "/" + kArchiveManifestName).c_str(), &ps) == 0)
            info.file_bytes += u64(ps.st_size);
    }

    info_ = std::move(info);
    archive_mode_ = true;
    problems_.assign(n, std::string());
    marks_.assign(n, std::vector<Mark>());
    raw_pieces_.assign(n, RawPiece{});

    const std::string parity_path = dir + "/" + man.parity_name;
    u64 parity_size = 0;
    u32 parity_crc = 0;
    std::string parity_reason;
    const bool parity_ok = check_archive_member(parity_path, man.parity_bytes,
                                                man.parity_crc32, parity_size,
                                                parity_crc, parity_reason);

    std::vector<bool> good(n, false);
    std::vector<std::string> reasons(n);
    for (size_t i = 0; i < n; ++i) {
        const ArchiveManifest::Piece& p = man.pieces[i];
        u64 actual_size = 0;
        u32 actual_crc = 0;
        good[i] = check_archive_member(dir + "/" + p.name, p.bytes, p.crc32,
                                       actual_size, actual_crc, reasons[i]);
    }
    std::vector<size_t> bad;
    for (size_t i = 0; i < n; ++i)
        if (!good[i]) bad.push_back(i);

    auto open_piece = [&](size_t i) -> std::FILE* {
        return std::fopen((dir + "/" + man.pieces[i].name).c_str(), "rb");
    };

    if (bad.empty()) {
        // All sound files intact: trust them directly.
        for (size_t i = 0; i < n; ++i) {
            raw_pieces_[i].f = open_piece(i);
            raw_pieces_[i].bytes = man.pieces[i].bytes;
            if (!raw_pieces_[i].f) problems_[i] = "cannot open piece file";
        }
        return Status::Ok;
    }

    if (bad.size() == 1 && parity_ok) {
        // Exactly one damaged sound file and a usable parity: reconstruct it
        // from the parity plus every intact piece, then authenticate the
        // result against the manifest CRC.
        const size_t bi = bad[0];
        std::vector<std::FILE*> handles(n, nullptr);
        bool sources_ok = true;
        for (size_t j = 0; j < n; ++j) {
            if (j == bi) continue;
            handles[j] = open_piece(j);
            if (!handles[j]) sources_ok = false;
        }
        std::FILE* parity_f = std::fopen(parity_path.c_str(), "rb");
        std::FILE* recovered = std::tmpfile();
        if (!sources_ok || !parity_f || !recovered) {
            if (err) *err = "archive recovery could not open all source files";
            for (std::FILE* h : handles) if (h) std::fclose(h);
            if (parity_f) std::fclose(parity_f);
            if (recovered) std::fclose(recovered);
            problems_[bi] = "single-piece recovery failed: an intact source is unreadable";
            return Status::Ok;  // open still succeeds; segment is unreadable
        }
        bool rebuilt = xor_reconstruct_piece(man, bi, handles, parity_f, recovered);
        u64 rec_size = 0;
        u32 rec_crc = 0;
        bool authenticated = rebuilt && crc_of_open_file(recovered, rec_size, rec_crc) &&
                              rec_size == man.pieces[bi].bytes &&
                              rec_crc == man.pieces[bi].crc32;
        std::fclose(parity_f);
        for (size_t j = 0; j < n; ++j) {
            if (j == bi) continue;
            if (authenticated) {
                raw_pieces_[j].f = handles[j];  // transferred to Reel::close()
                raw_pieces_[j].bytes = man.pieces[j].bytes;
            } else if (handles[j]) {
                std::fclose(handles[j]);
            }
        }
        if (authenticated) {
            raw_pieces_[bi].f = recovered;  // anonymous temp holds reconstruction
            raw_pieces_[bi].bytes = man.pieces[bi].bytes;
            raw_pieces_[bi].recovered = true;
            info_.segments[bi].archive_recovered = true;
            problems_[bi].clear();
        } else {
            std::fclose(recovered);
            problems_[bi] = "piece " + man.pieces[bi].name + " damaged (" +
                            reasons[bi] + "); XOR reconstruction failed CRC";
        }
        return Status::Ok;
    }

    // Two or more damaged pieces (or one damaged piece with unusable parity):
    // the single parity cannot restore the loss.  Trust only intact pieces and
    // mark every damaged timeline span unreadable for the comparator.
    for (size_t i = 0; i < n; ++i) {
        if (good[i]) {
            raw_pieces_[i].f = open_piece(i);
            raw_pieces_[i].bytes = man.pieces[i].bytes;
            if (!raw_pieces_[i].f) problems_[i] = "cannot open piece file";
        } else if (bad.size() >= 2) {
            problems_[i] = std::to_string(bad.size()) +
                           " archive pieces failed verification; one XOR parity "
                           "shard restores at most one piece, so this span is not "
                           "recovered (" + reasons[i] + ")";
        } else {
            problems_[i] = "piece damaged and parity unusable (" + parity_reason +
                           "); cannot recover (" + reasons[i] + ")";
        }
    }
    return Status::Ok;
}

bool Reel::segment_recovered(size_t index) const {
    return index < info_.segments.size() && info_.segments[index].archive_recovered;
}

const std::string& Reel::segment_piece_name(size_t index) const {
    static const std::string kEmpty;
    if (index >= info_.segments.size()) return kEmpty;
    return info_.segments[index].archive_name;
}

// Raw PCM piece decode: the piece file is exactly the segment's restored
// samples serialized as little-endian i16, so a span is a straight byte read.
Status Reel::decode_raw_span(size_t index, u64 begin_in_seg, u64 count,
                            i16* out) const {
    const Segment& s = info_.segments[index];
    if (begin_in_seg > s.sample_count || count > s.sample_count - begin_in_seg)
        return Status::BadArgument;
    if (count == 0) return Status::Ok;
    const RawPiece& rp = raw_pieces_[index];
    if (!rp.f) return Status::FormatError;

    const u64 byte_off = begin_in_seg * 2;
    const size_t need = size_t(count) * 2;
    if (std::fseek(rp.f, long(byte_off), SEEK_SET) != 0) return Status::IoError;
    if (little_endian_host()) {
        if (std::fread(out, 1, need, rp.f) != need) return Status::IoError;
        return Status::Ok;
    }
    std::vector<u8> tmp(1024);
    size_t got_total = 0;
    while (got_total < need) {
        size_t chunk = std::min(need - got_total, tmp.size());
        if (std::fread(tmp.data(), 1, chunk, rp.f) != chunk) return Status::IoError;
        for (size_t k = 0; k < chunk / 2; ++k)
            out[got_total / 2 + k] = rdi16(&tmp[k * 2]);
        got_total += chunk;
    }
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
        pos_in_seg - c.sample_pos <= kIndexStride)
        return true;   // short forward walk from the current cursor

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

bool Reel::load_block(Cursor& c, const Segment& s, std::FILE* f, detail::Reader* r) const {
    if (c.block_off + 5 > s.file_offset + s.file_bytes) return false;
    if (!r->seek(c.block_off)) return false;
    u8 bh[5];
    if (r->read(bh, 5) != 5) return false;
    c.block_kind = bh[0];
    c.block_remain = rd32(bh + 1);
    c.block_off += 5;
    if (c.block_kind != kBlockLiteral && c.block_kind != kBlockSilence) return false;
    if (c.block_remain == 0) return false;
    if (c.sample_pos + c.block_remain > s.sample_count) return false;
    (void)f;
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
    if (archive_mode_ && s.archive_raw)
        return decode_raw_span(index, begin_in_seg, count, out);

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
            if (!load_block(c, s, file_, &rd)) return Status::FormatError;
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
            if (!load_block(c, s, file_, &rd)) return Status::FormatError;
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

Status Reel::read_samples(u64 pos, u64 count, i16* out, std::string* err) const {
    if (err) err->clear();
    if (!is_open() || !out) {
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
    if (!is_open() || !out) {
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
    if (!reel.is_open() || index >= reel.info_.segments.size() || !out) {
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
