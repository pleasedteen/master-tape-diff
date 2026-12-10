// archcmp/archive.h -- split-file archival ("分件归档") for local reels.
//
// A split archive is a *directory* holding one raw little-endian mono 16-bit
// PCM sound file per timeline segment ("each sound file covers one continuous
// time span"), one byte-XOR parity file that makes any single damaged piece
// recoverable, and a binary manifest that is the trusted catalogue.
//
// The same timeline, segment numbering, segment boundaries and absolute sample
// positions as the single-file ACR1 reel are preserved: archcmp::Reel::open()
// accepts either an ACR1 file or an archive directory, and the comparison /
// random-access APIs work unchanged on both.
//
// Canonical delivery (the acceptance scenario): 32 Mi samples split into 8
// pieces of 4 Mi samples each -> 8 * 8 MiB PCM + one 8 MiB XOR parity + a
// small manifest = 72 MiB of payload/recovery bytes, inside the 74 MiB cap.
//
// Trust / recovery rules:
//   * A piece is good iff its declared length and CRC-32 over the raw bytes
//     match the manifest (a truncated file fails the length check).
//   * With exactly one bad piece and a good parity plus all other pieces, the
//     missing bytes are reconstructed block-by-block by XOR and the result is
//     CRC-checked before the segment is reported readable.  The archive alone
//     then reads back the whole master.
//   * With two (or more) bad pieces the single parity cannot restore them;
//     only the intact pieces are trusted and the damaged timeline spans are
//     reported as unreadable segments, so comparison against the old ACR1 reel
//     marks exactly the affected ranges (whole reel or selection).
#pragma once

#include "archcmp/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace archcmp {

// Fixed file names inside an archive directory.
inline constexpr const char* kArchiveManifestName = "manifest.arcm";
inline constexpr const char* kArchiveParityName = "parity.pcm";

// On-disk manifest constants (little-endian).  Magic spells "ARCM".
inline constexpr u32 kArchiveMagic = 0x4D435241u;
inline constexpr u32 kArchiveVersion = 1;
// Recovery scheme: one byte-wise XOR parity shard over all pieces (can restore
// exactly one damaged piece).
inline constexpr u32 kArchiveRecoveryXorParity = 1;

struct ArchiveManifest {
    u32 version = kArchiveVersion;
    u64 total_samples = 0;
    u32 sample_rate_hz = 0;
    u16 channels = 1;
    u16 bits_per_sample = 16;
    u32 recovery_kind = kArchiveRecoveryXorParity;
    u64 parity_bytes = 0;       // length of the parity file (== max piece bytes)
    u32 parity_crc32 = 0;      // CRC-32/IEEE over parity bytes
    std::string parity_name = kArchiveParityName;

    struct Piece {
        std::string id;         // exactly 16 raw tag bytes (NUL-padded)
        std::string name;       // flat file name inside the archive directory
        u64 timeline_start = 0; // absolute sample index of the piece start
        u64 sample_count = 0;   // restored samples (raw PCM frames)
        u64 bytes = 0;          // == sample_count * 2
        u32 crc32 = 0;          // CRC-32/IEEE over the raw PCM bytes
    };
    // Entries are stored in timeline order and tile [0, total_samples).
    std::vector<Piece> pieces;
};

// Reads and authenticates (trailing CRC) the manifest in `dir`.  Returns
// FormatError for a missing/malformed/tampered manifest.  Paths inside the
// manifest are restricted to flat file names (no directories / "..").
Status read_archive_manifest(const std::string& dir, ArchiveManifest& out,
                             std::string* err = nullptr);

// ---------------------------------------------------------------------------
// ArchiveWriter -- streams a split archive to a directory with O(block)
// memory.  Pieces are written in timeline order; the XOR parity and the
// manifest are produced at finish().
//
// Usage:
//   ArchiveWriter aw;
//   aw.create(dir, 44100, total_samples);
//   aw.begin_piece(id16, t0, count);
//   aw.append_samples(buf, n); ...   // raw LE i16, chunked any way you like
//   aw.end_piece();
//   ... more pieces ...
//   aw.finish();
// ---------------------------------------------------------------------------
class ArchiveWriter {
public:
    ArchiveWriter() = default;
    ~ArchiveWriter();

    ArchiveWriter(const ArchiveWriter&) = delete;
    ArchiveWriter& operator=(const ArchiveWriter&) = delete;

    // Creates the archive directory (created if missing) and prepares the
    // writer.  Existing piece files with the generated names are overwritten.
    Status create(const std::string& dir, u32 sample_rate_hz, u64 total_samples,
                  std::string* err = nullptr);

    // Starts the next piece.  Pieces must be appended in timeline order and
    // tile the timeline exactly; `id16` must be exactly 16 bytes.
    Status begin_piece(const std::string& id16, u64 timeline_start,
                       u64 sample_count, std::string* err = nullptr);

    // Appends n mono 16-bit samples to the open piece (serialized LE).
    Status append_samples(const i16* samples, u64 n, std::string* err = nullptr);

    // Closes the current piece; appended sample count must equal the declared
    // count.
    Status end_piece(std::string* err = nullptr);

    // Writes the XOR parity file and the CRC-protected manifest.
    Status finish(std::string* err = nullptr);

    // Abandons the write and removes the open piece file.
    void abort();

private:
    struct PieceRec {
        std::string id;
        std::string name;
        u64 t0 = 0, count = 0, bytes = 0;
        u32 crc = 0;
    };

    Status write_le(const u8* p, size_t n);  // to the current piece, updates CRC

    std::string dir_;
    u32 rate_ = 0;
    u64 total_ = 0;
    std::vector<PieceRec> pieces_;

    std::FILE* cur_ = nullptr;
    std::string cur_name_;
    u64 cur_count_ = 0;
    u64 cur_produced_ = 0;
    u64 cur_bytes_ = 0;
    u32 cur_crc_ = 0;
    bool open_ = false;
    std::vector<u8> scratch_;  // reused LE staging, 64 KiB
};

}  // namespace archcmp
