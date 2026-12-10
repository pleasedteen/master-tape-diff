# Reel container format (`ACR1`)

A reel is a single local file holding one mono 16-bit transcription of a
master, plus a trusted directory describing every segment on its timeline.
The file is readable at random offsets: a caller can open it, ask for any
sample span, and never needs to hold the whole reel in memory.

All integers are little-endian. All sample positions are absolute indices on
the timeline (`[0, total_samples)`), and all ranges are half-open.

## Layout

```
+----------------------------+ 0
| header (96 bytes)          |
+----------------------------+ dir_offset
| directory (12 + 64*n)      |
+----------------------------+ data_offset
| payloads (arbitrary order) |
+----------------------------+ file_size
```

### Header (96 bytes)

| offset | size | field |
|--------|------|-------|
| 0 | 4 | magic `ACR1` (`41 43 52 31`) |
| 4 | 4 | `header_bytes` = 96 |
| 8 | 8 | `total_samples` |
| 16 | 4 | `sample_rate_hz` |
| 20 | 2 | `channels` = 1 |
| 22 | 2 | `bits_per_sample` = 16 |
| 24 | 4 | `dir_offset` |
| 28 | 4 | `dir_bytes` = 12 + 64·n |
| 32 | 8 | `data_offset` |
| 40 | 8 | `data_bytes` |
| 48 | 48 | zero |

### Directory (the trusted catalogue)

| offset | size | field |
|--------|------|-------|
| 0 | 4 | magic `ACRD` as LE word (`43 52 44 31`) |
| 4 | 4 | `dir_bytes` again |
| 8 | 4 | `segment_count` |
| 12 | 64·n | entries |

Entry (64 bytes):

| offset | size | field |
|--------|------|-------|
| 0 | 16 | `seg_id` — opaque tag, echoed to callers |
| 16 | 8 | `timeline_start` |
| 24 | 8 | `sample_count` — restored samples |
| 32 | 8 | `file_offset` — payload offset |
| 40 | 8 | `file_bytes` — payload size |
| 48 | 4 | `payload_crc32` — CRC-32/IEEE over payload bytes |
| 52 | 4 | `flags` — must be 0; nonzero = unknown marker |
| 56 | 4 | `sound_crc32` — CRC-32/IEEE over restored samples, serialized LE i16 |
| 60 | 4 | zero |

Directory entries are stored in **timeline order**. Their timeline spans
tile the reel exactly:

```
seg[0].timeline_start == 0
seg[i].timeline_start == seg[i-1].timeline_start + seg[i-1].sample_count
seg[n-1].timeline_start + seg[n-1].sample_count == total_samples
```

File order is free: a segment's payload can sit anywhere in the data area,
so a reel may store the end of the timeline first, interleave, etc.

### Segment payload

```
u32 sample_count        -- must equal the directory's sample_count
repeat until sample_count samples are restored:
    u8  kind            -- 1 = literal, 2 = silence
    u32 n               -- block length in samples (n >= 1)
    if kind == 1: n * i16   little-endian samples
    if kind == 2: (no bytes; n zero samples)
```

A segment may mix literal and silence blocks in any proportions. A literal
block may hold a single sample (one record per sample) or span the whole
segment. A short recording therefore costs 7 bytes per sample
(5-byte block header + 2-byte sample), while a silence duration costs 5
bytes per block regardless of length. Both notations restore exactly the
same sample stream, so the notation never influences comparison results.

## Per-segment trust rules

A segment is **readable** iff all of the following hold; otherwise it is
marked unreadable and the rest of the reel still compares.

1. `flags == 0` (otherwise "unknown marker").
2. `file_offset` and `file_bytes` lie inside the declared data area, and
   `file_offset + file_bytes <= actual file size` (otherwise truncated /
   file range disagrees with the directory).
3. The payload's leading `u32` equals the directory's `sample_count`.
4. Every block header is present and its kind is 1 or 2; any other kind is
   an unknown marker.
5. The blocks restore exactly `sample_count` samples and consume exactly
   `file_bytes` bytes.
6. CRC-32 over the payload bytes matches `payload_crc32`.
7. CRC-32 over the restored samples matches `sound_crc32`. (For silence
   blocks this covers the restored zero samples, so a silently "shortened"
   run is caught.) The zero-run contribution is computed with the exact
   CRC-32 append-zero linear operator, so gigabyte-scale silence is verified
   in O(log n) matrix applications rather than byte by byte.

Because trust is decided per segment from `flags`, the directory range,
the payload CRC, the sound CRC and the block structure, a segment that fails
**only** the restored-sound check is unreadable even though its payload CRC
still matches. One damaged segment costs only that segment: the other
segments keep comparing and every sample position outside it is still
reported normally.

Container-level damage (bad header magic, directory magic/length, a broken
segment chain, directory outside the file) fails the open. Damage confined
to a payload only ever costs that segment.

## Comparison semantics

Both reels are addressed by absolute sample position, so point `p` compares
exactly `left[p]` with `right[p]` regardless of how either file is segmented,
where its segment payloads sit, or which notation each segment uses.

For each sample position:

| left | right | class |
|------|-------|-------|
| readable | readable, same sample | skipped |
| readable | readable, different | `different` |
| unreadable | readable | `only-left-unreadable` |
| readable | unreadable | `only-right-unreadable` |
| unreadable | unreadable | `both-unreadable` |

Adjacent positions of the same class merge into one range, across segment
boundaries and across windows. Reported ranges are maximal. A selection
`[b,e)` yields exactly the whole-reel result intersected with `[b,e)`.

Notation independence follows because comparison happens on restored
samples: in the demo pair, segment B is per-sample literal in the left reel
but a different layout with long silence runs in the right reel, and the
comparison still reports only the audio differences.
