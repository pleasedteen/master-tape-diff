// archcmp/writer.h -- local reel builder.
//
// The writer streams a reel to disk with O(1) memory: segment payloads are
// spooled to a temporary file as they are appended, then the final file is
// assembled as header + directory + payloads.  File order (the order payloads
// appear in the data area) is independent of timeline order, so test reels
// can deliberately store later segments first.
#pragma once

#include "archcmp/types.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace archcmp {

class ReelWriter {
public:
    ReelWriter() = default;
    ~ReelWriter();

    ReelWriter(const ReelWriter&) = delete;
    ReelWriter& operator=(const ReelWriter&) = delete;

    // Creates the target path (overwrites) and a spool file next to it.
    Status create(const std::string& path, u32 sample_rate_hz, u64 total_samples,
                  std::string* err = nullptr);

    // Starts a segment.  Segments need not be appended in timeline order.
    // `sample_count` is the number of restored samples the segment covers.
    Status begin_segment(const std::string& id16, u64 timeline_start,
                         u64 sample_count, std::string* err = nullptr);

    // Appends a literal block of n samples.  n may be as small as 1 (one
    // record per sample) or as large as the segment remainder.
    Status append_literal(const i16* samples, u64 n, std::string* err = nullptr);
    // Appends a silence block of n samples (a duration record).
    Status append_silence(u64 n, std::string* err = nullptr);

    // Closes the current segment; its appended samples must equal the
    // declared sample_count.
    Status end_segment(std::string* err = nullptr);

    // Writes the header and directory, copies the spooled payloads, and
    // closes the file.  Fails if a segment is still open or the timeline
    // does not tile [0,total_samples).
    Status finish(std::string* err = nullptr);

    // Abandons an in-progress write and removes partial files.
    void abort();

private:
    struct SegRec {
        std::string id;
        u64 t0 = 0, count = 0;
        u64 rel_off = 0, bytes = 0;
        u32 payload_crc = 0;
        u32 sound_crc = 0;
    };

    Status write_block_header(u8 kind, u32 n);
    Status write_bytes(const u8* p, size_t n);  // updates payload CRC

    std::string path_;
    std::string spool_path_;
    std::FILE* spool_ = nullptr;
    u64 total_samples_ = 0;
    u32 rate_ = 0;
    std::vector<SegRec> segs_;

    bool seg_open_ = false;
    SegRec cur_;
    u64 cur_produced_ = 0;
    u64 cur_bytes_ = 0;
    u32 cur_payload_crc_ = 0;
    u32 cur_sound_crc_ = 0;

    std::vector<std::uint8_t> scratch_;  // reused LE staging, 64 KiB
};

}  // namespace archcmp
