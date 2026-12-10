// archcmp/types.h -- core types shared by the reel reader, comparator, tools.
//
// Time is measured in samples (mono 16-bit at one rate per reel), so a
// position is an integer sample index in [0, total_samples).  All ranges are
// half-open: [begin, end).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace archcmp {

using i16 = std::int16_t;
using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class Status : int {
    Ok = 0,
    BadArgument,   // caller error (null output, range outside timeline ...)
    IoError,       // file could not be opened / read / seek
    FormatError,   // container or segment structure is malformed
};

const char* status_name(Status s);

namespace detail { class Reader; }

// ---------------------------------------------------------------------------
// Reel on-disk format.  The full description lives in docs/FORMAT.md; the
// authoritative summary:
//
//   A reel is one local file, randomly readable.  Header (96 bytes):
//     [0,4)    magic 0x31435241 ("ACR1")
//     [4,8)    u32 header_bytes (must be 96)
//     [8,16)   u64 total_samples
//     [16,20)  u32 sample_rate_hz
//     [20,22)  u16 channels (must be 1)
//     [22,24)  u16 bits_per_sample (must be 16)
//     [24,28)  u32 dir_offset
//     [28,32)  u32 dir_bytes (12 + 64*segment_count)
//     [32,40)  u64 data_offset
//     [40,48)  u64 data_bytes
//     [48,96)  zero
//
//   Directory at dir_offset (the trusted per-reel catalogue):
//     [0,4)    magic 0x31445243 ("ACRD" as LE word)
//     [4,8)    u32 dir_bytes (repeated)
//     [8,12)   u32 segment_count
//     then segment_count entries of 64 bytes:
//       [0,16)   seg_id[16]      opaque tag, echoed to callers
//       [16,24)  u64 timeline_start
//       [24,32)  u64 sample_count   (restored samples)
//       [32,40)  u64 file_offset    (payload offset)
//       [40,48)  u64 file_bytes     (payload size)
//       [48,52)  u32 payload_crc32  CRC32 over payload bytes
//       [52,56)  u32 flags          must be 0 (nonzero = unknown marker)
//       [56,60)  u32 sound_crc32    CRC32 over restored int16 samples, LE
//       [60,64)  zero
//
//   Segments tile the timeline end-to-end (t0 of segment i+1 == t0+count of
//   segment i, first t0 == 0, last end == total_samples).  They may sit in
//   any order inside the file, at any offset.
//
//   Payload of a segment:
//     u32 sample_count            must equal the directory's sample_count
//     blocks until sample_count is reached:
//       u8  kind                 1 = literal samples, 2 = silence
//       u32 n                    block length in samples
//       (literal only) n * i16   little-endian samples
//     kinds other than 1/2 are an "unknown marker" -> segment unreadable.
//     A segment may mix literal and silence blocks freely; literal blocks
//     may be one sample per block or span the whole segment.
// ---------------------------------------------------------------------------

struct Segment {
    std::string id;          // raw 16-byte tag
    std::string id_display;  // printable form (non-printables as \xNN)
    u64 timeline_start = 0;
    u64 sample_count   = 0;   // restored samples
    u64 file_offset    = 0;   // payload offset
    u64 file_bytes     = 0;   // payload size
    u32 payload_crc32  = 0;
    u32 sound_crc32    = 0;
    u32 flags          = 0;

    u64 timeline_end() const { return timeline_start + sample_count; }
};

struct ReelInfo {
    u64 total_samples = 0;
    u32 sample_rate_hz = 0;
    u16 channels = 0;
    u16 bits_per_sample = 0;
    u32 header_bytes = 0;
    u64 dir_offset = 0;
    u32 dir_bytes = 0;
    u64 data_offset = 0;
    u64 data_bytes = 0;
    u64 file_bytes = 0;
    std::vector<Segment> segments;
};

// ---------------------------------------------------------------------------
// Comparison results
// ---------------------------------------------------------------------------
enum class DiffKind : int {
    Same = 0,                 // both readable, identical sound (never reported)
    Different = 1,            // both readable, sound differs
    OnlyLeftUnreadable = 2,   // left reel's segment unreadable, right readable
    OnlyRightUnreadable = 3,  // right reel's segment unreadable, left readable
    BothUnreadable = 4,       // both reels' segments unreadable
};

const char* diff_kind_name(DiffKind k);

struct DiffRange {
    DiffKind kind;
    u64 begin;   // inclusive
    u64 end;     // exclusive
};

struct ReelError {
    Status status = Status::Ok;
    std::string message;
};

// ---------------------------------------------------------------------------

// Opens and validates a reel.  Container + directory must verify, otherwise
// open fails.  Each segment is then verified independently (payload CRC,
// structure, restored sample count, sound CRC, truncation, unknown marker).
// A failing segment is marked unreadable; open still succeeds and the other
// segments compare normally.
//
// Segment verification fails (segment unreadable) when any of these hold:
//   * payload CRC disagrees, or the directory's file range leaves the file
//   * a block header / literal sample run is truncated
//   * a block kind other than literal/silence appears ("unknown marker")
//   * restored sample count differs from the directory's sample_count
//   * payload bytes remain after sample_count is reached
//   * the restored-sound CRC disagrees with the directory
class Reel {
public:
    Reel();
    ~Reel();

    Reel(const Reel&) = delete;
    Reel& operator=(const Reel&) = delete;
    Reel(Reel&&) = delete;
    Reel& operator=(Reel&&) = delete;

    Status open(const std::string& path, std::string* err = nullptr);
    Status close();
    bool   is_open() const { return info_.total_samples != 0; }

    const ReelInfo& info() const { return info_; }
    const std::string& path() const { return path_; }

    bool segment_readable(size_t index) const;
    const std::string& segment_problem(size_t index) const;

    // Reads `count` restored samples starting at absolute position `pos`.
    // The span must stay inside one readable segment (use read_range /
    // read_segment to cross segments); otherwise BadArgument.
    Status read_samples(u64 pos, u64 count, i16* out, std::string* err = nullptr) const;

    // Reads [begin,end) crossing readable segments.  If the span touches an
    // unreadable segment, returns FormatError naming it; callers wanting
    // partial data consult segment_readable() and read_segment().
    Status read_range(u64 begin, u64 end, i16* out, std::string* err = nullptr) const;

    // Segment boundaries on the timeline (by index, timeline order).  Handy
    // for callers that report results per segment rather than per range.
    u64 segment_begin(size_t index) const;
    u64 segment_end(size_t index) const;

    // Positions the segment cursor.  After a successful call, next_block()
    // reports the next literal/silence block of `index` at or after the given
    // in-segment position, clipped to that position.  The block's start
    // position is available as cursor_pos().
    Status seek_segment(size_t index, u64 pos_in_seg) const;

    // Block-level cursors, used by the comparator to compare restored samples
    // without materializing them.  next_block returns false on a malformed
    // payload; otherwise it fills the current block's remaining length and
    // kind (1 literal / 2 silence) and the file offset of its remaining
    // literal bytes.  consume advances the cursor by n samples inside that
    // block (n <= rem).  These never move the sample cursor used by
    // read_samples().
    struct BlockView {
        u64 pos = 0;      // in-segment position of the block's first sample
        u64 rem = 0;      // samples remaining in the block from `pos`
        u8 kind = 0;
        u64 data_off = 0; // file offset of the first remaining literal sample
    };
    bool next_block(BlockView* out) const;
    bool consume(u64 n) const;
    u64 cursor_pos() const;

    // Reads `count` restored samples from a literal run starting at file offset
    // `off` (a BlockView's data_off).  Independent of the block cursor, so the
    // comparator can stream literal audio while its cursors stay put.  When
    // `keys` is non-null it must hold 16 little-endian i16 words; samples are
    // summed modulo 2^32 so callers can prove a long literal run is zero.
    Status read_literal_span(u64 off, u64 count, i16* out, u32* keys,
                             std::string* err = nullptr) const;

private:
    friend Status read_segment(const Reel&, size_t, u64, u64, i16*, std::string*);

    struct Mark {
        u64 sample_pos;   // position within the segment
        u64 block_off;    // file offset of the block header starting at/below it
    };
    struct Cursor {
        bool valid = false;
        size_t seg = 0;
        u64 sample_pos = 0;   // next unread position within segment
        u64 block_off = 0;    // file offset of current/pending block header
        u32 block_remain = 0;
        u8 block_kind = 0;
    };

    std::string path_;
    std::FILE* file_ = nullptr;
    ReelInfo info_;
    std::vector<std::string> problems_;            // "", per segment
    std::vector<std::vector<Mark>> marks_;         // sparse block index
    std::unique_ptr<detail::Reader> reader_;
    mutable std::unique_ptr<detail::Reader> lit_reader_;  // comparator literal reads
    mutable Cursor cursor_;

    std::string verify_payload(size_t index, u64 file_size);
    size_t find_segment(u64 pos) const;
    bool seek_cursor(size_t index, u64 pos_in_seg, bool jump) const;
    bool load_block(Cursor& c, const Segment& s) const;
    Status decode_span(size_t index, u64 begin_in_seg, u64 count, i16* out) const;
};

Status read_segment(const Reel& reel, size_t index, u64 begin_in_seg, u64 count,
                    i16* out, std::string* err = nullptr);

// Re-verifies one segment's restored sound against its directory entry by
// re-decoding it through the normal access path.
Status verify_segment(const Reel& reel, size_t index, std::string* err = nullptr);

// ---------------------------------------------------------------------------
// Comparison API
// ---------------------------------------------------------------------------

// Compares [begin,end) clamped to the common timeline.  Emits merged runs of
// differing / unreadable kinds in sample order; identical runs are skipped.
// Consecutive samples of the same kind merge into one range regardless of
// segment boundaries.  The sink returns false to stop early.  Streaming: the
// working set is O(window), independent of reel length.
Status compare_range(const Reel& left, const Reel& right, u64 begin, u64 end,
                     const std::function<bool(const DiffRange&)>& sink,
                     ReelError* err = nullptr);

// compare_range(0, common_total).
Status compare_whole(const Reel& left, const Reel& right,
                     const std::function<bool(const DiffRange&)>& sink,
                     ReelError* err = nullptr);

// Static working-set description for this pair.
struct MemoryModel {
    size_t window_samples = 0;
    size_t window_bytes_per_reel = 0;
    size_t read_buffer_bytes_per_reel = 0;
    size_t directory_bytes = 0;  // both reels, resident after open
};
MemoryModel memory_model(const Reel& left, const Reel& right);

}  // namespace archcmp
