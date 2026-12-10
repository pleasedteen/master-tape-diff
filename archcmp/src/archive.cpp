// src/archive.cpp -- split-file archive writer and manifest codec.
//
// The archive layout is documented in docs/FORMAT.md ("Split-file archive
// (ARCM)").  All integers are little-endian.  The writer never holds a whole
// piece: samples are staged through a 64 KiB LE buffer and the parity is
// computed block-by-block after all pieces are closed.
#include "archcmp/archive.h"

#include "crc32.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace archcmp {

namespace {

constexpr size_t kIoBlock = 65536;

void wr32(std::vector<u8>& out, u32 v) {
    out.push_back(u8(v));
    out.push_back(u8(v >> 8));
    out.push_back(u8(v >> 16));
    out.push_back(u8(v >> 24));
}
void wr16(std::vector<u8>& out, u16 v) {
    out.push_back(u8(v));
    out.push_back(u8(v >> 8));
}
void wr64(std::vector<u8>& out, u64 v) {
    wr32(out, u32(v));
    wr32(out, u32(v >> 32));
}
void wr_bytes(std::vector<u8>& out, const void* p, size_t n) {
    const u8* b = static_cast<const u8*>(p);
    out.insert(out.end(), b, b + n);
}

u32 rd32(const u8* p) {
    return u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16) | (u32(p[3]) << 24);
}
u64 rd64(const u8* p) { return u64(rd32(p)) | (u64(rd32(p + 4)) << 32); }

bool flat_name_ok(const std::string& name) {
    if (name.empty() || name.size() > 255) return false;
    if (name[0] == '.' ) return false;  // no hidden / "." / ".."
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
        return false;
    if (name == "." || name == "..") return false;
    for (char c : name) {
        unsigned char uc = unsigned(c);
        if (c < 0x20) return false;  // control chars
        if (uc == 0x7F) return false;
    }
    return true;
}

// mkdir -p semantics for the archive directory path.
bool ensure_directory(const std::string& path) {
    if (path.empty()) return false;
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') { cur = "/"; i = 1; }
    while (i < path.size()) {
        size_t slash = path.find('/', i);
        std::string comp = path.substr(i, slash == std::string::npos ? std::string::npos
                                                                     : slash - i);
        if (!comp.empty()) {
            cur += comp;
            if (::mkdir(cur.c_str(), 0775) != 0 && errno != EEXIST) return false;
            struct stat cs {};
            if (::stat(cur.c_str(), &cs) != 0 || !S_ISDIR(cs.st_mode)) return false;
        }
        if (slash == std::string::npos) break;
        cur.push_back('/');
        i = slash + 1;
    }
    return true;
}

// Minimal bounds-checked cursor over a manifest body.
class ManifestReader {
public:
    ManifestReader(const u8* p, size_t n) : p_(p), n_(n) {}

    bool ok() const { return ok_; }
    size_t pos() const { return pos_; }
    size_t remaining() const { return n_ - pos_; }

    u32 read_u32() {
        if (pos_ + 4 > n_) return fail();
        u32 v = rd32(p_ + pos_);
        pos_ += 4;
        return v;
    }
    u16 read_u16() {
        if (pos_ + 2 > n_) return fail();
        u16 v = u16(p_[pos_]) | (u16(p_[pos_ + 1]) << 8);
        pos_ += 2;
        return v;
    }
    u64 read_u64() {
        if (pos_ + 8 > n_) return fail();
        u64 v = rd64(p_ + pos_);
        pos_ += 8;
        return v;
    }
    std::string fixed(size_t k) {
        if (pos_ + k > n_) { fail(); return std::string(); }
        std::string s(reinterpret_cast<const char*>(p_ + pos_), k);
        pos_ += k;
        return s;
    }
    std::string named() {
        u32 len = read_u32();
        if (!ok_ || len > 255) { ok_ = false; return std::string(); }
        return fixed(len);
    }

private:
    u32 fail() { ok_ = false; return 0; }
    const u8* p_;
    size_t n_;
    size_t pos_ = 0;
    bool ok_ = true;
};

Status io_fail(const std::string& what, std::string* err, Status s = Status::IoError) {
    if (err) *err = what + ": " + std::strerror(errno);
    return s;
}

}  // namespace

// ---------------------------------------------------------------------------
// Manifest read
// ---------------------------------------------------------------------------

Status read_archive_manifest(const std::string& dir, ArchiveManifest& out,
                             std::string* err) {
    if (err) err->clear();
    const std::string path = dir + "/" + kArchiveManifestName;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "cannot open archive manifest " + path;
        return Status::IoError;
    }
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        if (err) *err = "cannot seek manifest";
        return Status::IoError;
    }
    long len_l = std::ftell(f);
    if (len_l < 0) { std::fclose(f); if (err) *err = "cannot size manifest"; return Status::IoError; }
    size_t len = size_t(len_l);
    if (len < 4 + 4 || len > 1u << 20) {
        std::fclose(f);
        if (err) *err = "manifest size out of range";
        return Status::FormatError;
    }
    if (std::fseek(f, 0, SEEK_SET) != 0) { std::fclose(f); return Status::IoError; }
    std::vector<u8> buf(len);
    if (std::fread(buf.data(), 1, len, f) != len) {
        std::fclose(f);
        if (err) *err = "short read of manifest";
        return Status::IoError;
    }
    std::fclose(f);

    // Last four bytes are CRC-32 over the body.
    const u32 stored_crc = rd32(buf.data() + len - 4);
    const u32 calc_crc = crc32_bytes(buf.data(), len - 4);
    if (stored_crc != calc_crc) {
        if (err) *err = "manifest CRC mismatch (manifest damaged)";
        return Status::FormatError;
    }

    ManifestReader mr(buf.data(), len - 4);
    if (mr.read_u32() != kArchiveMagic) {
        if (err) *err = "bad archive manifest magic";
        return Status::FormatError;
    }
    ArchiveManifest m;
    m.version = mr.read_u32();
    m.total_samples = mr.read_u64();
    m.sample_rate_hz = mr.read_u32();
    m.channels = mr.read_u16();
    m.bits_per_sample = mr.read_u16();
    u32 npieces = mr.read_u32();
    m.recovery_kind = mr.read_u32();
    m.parity_bytes = mr.read_u64();
    m.parity_crc32 = mr.read_u32();
    m.parity_name = mr.named();

    if (!mr.ok() || m.version != kArchiveVersion) {
        if (err) *err = "unsupported archive manifest version";
        return Status::FormatError;
    }
    if (m.channels != 1 || m.bits_per_sample != 16 || m.sample_rate_hz == 0 ||
        m.total_samples == 0) {
        if (err) *err = "archive must be mono 16-bit with a rate and timeline";
        return Status::FormatError;
    }
    if (m.recovery_kind != kArchiveRecoveryXorParity) {
        if (err) *err = "unknown archive recovery scheme";
        return Status::FormatError;
    }
    if (npieces == 0 || npieces > 100000) {
        if (err) *err = "bad piece count";
        return Status::FormatError;
    }
    if (!flat_name_ok(m.parity_name)) {
        if (err) *err = "bad parity file name in manifest";
        return Status::FormatError;
    }

    m.pieces.reserve(npieces);
    u64 expect_t0 = 0;
    u64 max_bytes = 0;
    for (u32 i = 0; i < npieces; ++i) {
        ArchiveManifest::Piece p;
        p.id = mr.fixed(16);
        p.timeline_start = mr.read_u64();
        p.sample_count = mr.read_u64();
        p.bytes = mr.read_u64();
        p.crc32 = mr.read_u32();
        p.name = mr.named();
        if (!mr.ok()) {
            if (err) *err = "truncated manifest piece record";
            return Status::FormatError;
        }
        if (p.sample_count == 0 || p.bytes != p.sample_count * 2) {
            if (err) *err = "piece " + std::to_string(i) + " has bad sample/byte count";
            return Status::FormatError;
        }
        if (p.timeline_start != expect_t0) {
            if (err) *err = "piece chain does not tile the timeline at piece " +
                            std::to_string(i);
            return Status::FormatError;
        }
        expect_t0 += p.sample_count;
        max_bytes = std::max(max_bytes, p.bytes);
        if (!flat_name_ok(p.name)) {
            if (err) *err = "bad piece file name in manifest";
            return Status::FormatError;
        }
        m.pieces.push_back(std::move(p));
    }
    if (mr.pos() != len - 4 || expect_t0 != m.total_samples) {
        if (err) *err = "manifest trailing bytes or timeline length mismatch";
        return Status::FormatError;
    }
    if (m.parity_bytes != max_bytes) {
        if (err) *err = "parity length does not cover the largest piece";
        return Status::FormatError;
    }

    out = std::move(m);
    return Status::Ok;
}

// ---------------------------------------------------------------------------
// ArchiveWriter
// ---------------------------------------------------------------------------

ArchiveWriter::~ArchiveWriter() {
    if (open_) abort();
}

Status ArchiveWriter::create(const std::string& dir, u32 sample_rate_hz,
                            u64 total_samples, std::string* err) {
    if (err) err->clear();
    abort();
    if (total_samples == 0 || sample_rate_hz == 0) {
        if (err) *err = "total_samples and sample_rate must be non-zero";
        return Status::BadArgument;
    }
    if (!ensure_directory(dir))
        return io_fail("cannot create archive directory " + dir, err);
    struct stat st {};
    if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (err) *err = "archive path is not a directory: " + dir;
        return Status::IoError;
    }
    dir_ = dir;
    rate_ = sample_rate_hz;
    total_ = total_samples;
    pieces_.clear();
    scratch_.resize(kIoBlock);
    return Status::Ok;
}

Status ArchiveWriter::write_le(const u8* p, size_t n) {
    if (std::fwrite(p, 1, n, cur_) != n) return Status::IoError;
    cur_crc_ = crc32_update(cur_crc_, p, n);
    cur_bytes_ += n;
    return Status::Ok;
}

Status ArchiveWriter::begin_piece(const std::string& id16, u64 timeline_start,
                                  u64 sample_count, std::string* err) {
    if (err) err->clear();
    if (dir_.empty()) {
        if (err) *err = "writer not created";
        return Status::BadArgument;
    }
    if (open_) {
        if (err) *err = "a piece is already open";
        return Status::BadArgument;
    }
    if (id16.size() != 16) {
        if (err) *err = "piece id must be exactly 16 bytes";
        return Status::BadArgument;
    }
    if (sample_count == 0) {
        if (err) *err = "piece sample_count must be > 0";
        return Status::BadArgument;
    }
    const u64 expect_t0 = pieces_.empty() ? 0 : pieces_.back().t0 + pieces_.back().count;
    if (timeline_start != expect_t0) {
        if (err) *err = "pieces must be appended in contiguous timeline order; expected t0 " +
                        std::to_string(expect_t0);
        return Status::BadArgument;
    }
    if (sample_count > total_ - timeline_start) {
        if (err) *err = "piece outside timeline";
        return Status::BadArgument;
    }

    const size_t idx = pieces_.size();
    char name[32];
    std::snprintf(name, sizeof name, "piece_%04zu.pcm", idx);
    cur_name_ = name;
    const std::string path = dir_ + "/" + cur_name_;
    cur_ = std::fopen(path.c_str(), "wb");
    if (!cur_) return io_fail("cannot create piece file " + path, err);

    cur_count_ = sample_count;
    cur_produced_ = 0;
    cur_bytes_ = 0;
    cur_crc_ = 0xFFFFFFFFu;
    open_ = true;

    PieceRec rec;
    rec.id = id16;
    rec.name = cur_name_;
    rec.t0 = timeline_start;
    rec.count = sample_count;
    pieces_.push_back(std::move(rec));  // metadata completed at end_piece
    return Status::Ok;
}

Status ArchiveWriter::append_samples(const i16* samples, u64 n, std::string* err) {
    if (err) err->clear();
    if (!open_ || !cur_ || !samples || n == 0) {
        if (err) *err = "no open piece or empty sample run";
        return Status::BadArgument;
    }
    if (n > cur_count_ - cur_produced_) {
        if (err) *err = "sample run exceeds piece remainder";
        return Status::BadArgument;
    }
    u64 left = n;
    const i16* p = samples;
    while (left) {
        u32 take = u32(left < 32768 ? left : 32768);
        u8* le = scratch_.data();
        for (u32 k = 0; k < take; ++k) {
            u16 v = u16(p[k]);
            le[k * 2] = u8(v);
            le[k * 2 + 1] = u8(v >> 8);
        }
        Status st = write_le(le, size_t(take) * 2);
        if (st != Status::Ok) {
            if (err) *err = "piece write failed";
            return st;
        }
        cur_produced_ += take;
        p += take;
        left -= take;
    }
    return Status::Ok;
}

Status ArchiveWriter::end_piece(std::string* err) {
    if (err) err->clear();
    if (!open_ || !cur_) {
        if (err) *err = "no open piece";
        return Status::BadArgument;
    }
    if (cur_produced_ != cur_count_) {
        if (err) *err = "piece produced " + std::to_string(cur_produced_) +
                        " samples, declared " + std::to_string(cur_count_);
        return Status::FormatError;
    }
    if (std::fclose(cur_) != 0) {
        cur_ = nullptr;
        open_ = false;
        if (err) *err = "piece close failed";
        return Status::IoError;
    }
    cur_ = nullptr;
    open_ = false;
    PieceRec& rec = pieces_.back();
    rec.bytes = cur_bytes_;
    rec.crc = cur_crc_ ^ 0xFFFFFFFFu;
    if (rec.bytes != rec.count * 2) {
        if (err) *err = "internal byte/sample count mismatch";
        return Status::FormatError;
    }
    return Status::Ok;
}

Status ArchiveWriter::finish(std::string* err) {
    if (err) err->clear();
    if (open_) {
        if (err) *err = "a piece is still open";
        return Status::BadArgument;
    }
    if (pieces_.empty()) {
        if (err) *err = "no pieces written";
        return Status::BadArgument;
    }
    u64 expect = 0;
    u64 max_bytes = 0;
    for (const PieceRec& p : pieces_) {
        if (p.t0 != expect) {
            if (err) *err = "timeline not contiguous at " + std::to_string(expect);
            return Status::FormatError;
        }
        expect += p.count;
        max_bytes = std::max(max_bytes, p.bytes);
    }
    if (expect != total_) {
        if (err) *err = "pieces end at " + std::to_string(expect) +
                        ", total is " + std::to_string(total_);
        return Status::FormatError;
    }

    // --- XOR parity, block by block over the largest piece length.  Shorter
    // pieces contribute implicit zero bytes past their end, matching the
    // recovery equation used by the reader.
    const std::string parity_path = dir_ + "/" + kArchiveParityName;
    std::FILE* parity = std::fopen(parity_path.c_str(), "wb");
    if (!parity) return io_fail("cannot create parity file " + parity_path, err);

    std::vector<std::FILE*> handles(pieces_.size(), nullptr);
    for (size_t i = 0; i < pieces_.size(); ++i) {
        handles[i] = std::fopen((dir_ + "/" + pieces_[i].name).c_str(), "rb");
        if (!handles[i]) {
            if (err) *err = "cannot reopen piece for parity: " + pieces_[i].name;
            for (std::FILE* h : handles) if (h) std::fclose(h);
            std::fclose(parity);
            std::remove(parity_path.c_str());
            return Status::IoError;
        }
    }

    std::vector<u8> acc(kIoBlock), blk(kIoBlock);
    u32 parity_crc = 0xFFFFFFFFu;
    u64 off = 0;
    bool ok = true;
    while (off < max_bytes && ok) {
        size_t len = size_t(std::min<u64>(kIoBlock, max_bytes - off));
        std::memset(acc.data(), 0, len);
        for (size_t i = 0; i < pieces_.size(); ++i) {
            u64 lb = pieces_[i].bytes;
            if (off >= lb) continue;
            size_t avail = size_t(std::min<u64>(len, lb - off));
            if (std::fseek(handles[i], long(off), SEEK_SET) != 0 ||
                std::fread(blk.data(), 1, avail, handles[i]) != avail) {
                ok = false;
                break;
            }
            for (size_t k = 0; k < avail; ++k) acc[k] ^= blk[k];
        }
        if (ok && (std::fwrite(acc.data(), 1, len, parity) != len)) ok = false;
        if (ok) parity_crc = crc32_update(parity_crc, acc.data(), len);
        off += len;
    }
    for (std::FILE* h : handles) std::fclose(h);
    if (std::fclose(parity) != 0) ok = false;
    if (!ok) {
        std::remove(parity_path.c_str());
        if (err) *err = "parity generation failed";
        return Status::IoError;
    }
    const u32 parity_crc_final = parity_crc ^ 0xFFFFFFFFu;

    // --- Manifest body + trailing CRC.
    std::vector<u8> body;
    body.reserve(128 + pieces_.size() * 80);
    wr32(body, kArchiveMagic);
    wr32(body, kArchiveVersion);
    wr64(body, total_);
    wr32(body, rate_);
    wr16(body, 1);  // channels
    wr16(body, 16); // bits per sample
    wr32(body, u32(pieces_.size()));
    wr32(body, kArchiveRecoveryXorParity);
    wr64(body, max_bytes);
    wr32(body, parity_crc_final);
    wr32(body, u32(std::strlen(kArchiveParityName)));
    wr_bytes(body, kArchiveParityName, std::strlen(kArchiveParityName));
    for (const PieceRec& p : pieces_) {
        u8 id[16] = {0};
        std::memcpy(id, p.id.data(), 16);
        wr_bytes(body, id, 16);
        wr64(body, p.t0);
        wr64(body, p.count);
        wr64(body, p.bytes);
        wr32(body, p.crc);
        wr32(body, u32(p.name.size()));
        wr_bytes(body, p.name.data(), p.name.size());
    }
    const u32 manifest_crc = crc32_bytes(body.data(), body.size());
    wr32(body, manifest_crc);

    const std::string manifest_path = dir_ + "/" + kArchiveManifestName;
    std::FILE* mf = std::fopen(manifest_path.c_str(), "wb");
    if (!mf) return io_fail("cannot create manifest " + manifest_path, err);
    if (std::fwrite(body.data(), 1, body.size(), mf) != body.size() ||
        std::fclose(mf) != 0) {
        std::remove(manifest_path.c_str());
        if (err) *err = "manifest write failed";
        return Status::IoError;
    }
    return Status::Ok;
}

void ArchiveWriter::abort() {
    if (cur_) {
        std::fclose(cur_);
        cur_ = nullptr;
    }
    if (open_ && !cur_name_.empty() && !dir_.empty())
        std::remove((dir_ + "/" + cur_name_).c_str());
    open_ = false;
    cur_name_.clear();
    pieces_.clear();
    dir_.clear();
    rate_ = 0;
    total_ = 0;
}

}  // namespace archcmp
