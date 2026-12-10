# archcmp — archival reel comparison library

A C++17 library for an audio-review workstation. It opens two local reels
(two digital transcriptions of the same master) and reports where their
sound differs, sample-aligned, over the whole reel or a chosen selection.
It is designed to be called in-process from the workstation.

## Build

```sh
make            # build/libarchcmp.a, build/reelgen, build/reelcmp,
                # build/reelinfo, build/replay, build/archgen, build/archaudit
make test       # unit + randomized differential tests (ACR1 and ARCM archives)
make demo       # run both demo/run_replay.sh and demo/run_archive.sh
make archive-demo  # only the split-file archive acceptance script
```

Only the C++ standard library is needed. No third-party dependencies.

## Split-file archives (分件归档)

Besides the single-file `ACR1` reel, the library supports a **split archive**
(`ARCM`): a directory with one raw little-endian 16-bit PCM sound file per
segment (each file covers one continuous time span), one byte-XOR parity
shard that restores any single damaged piece, and a CRC-protected manifest.
`Reel::open(path)` auto-detects a directory and opens it as an archive, so
segment numbers, segment boundaries, sample positions, `read_samples` /
`read_range`, and `compare_whole` / `compare_range` all work exactly as on
the old single-file reel — including `reelcmp`, `replay`, `reelinfo` and
`examples/caller.cc`.

Build the canonical 32 Mi-sample / 4 Mi-per-piece delivery (8 × 8 MiB PCM
pieces + 8 MiB parity + manifest = **72.001 MiB**, under the 74 MiB cap) and
the matching old ACR1 reel:

```sh
./build/archgen gen demo/out/arc --total 32Mi --piece 4Mi \
    --seed 20261210 --old demo/out/old.acr
```

Damage a copy and audit it against the old reel (the audit process prints
its peak RSS on the `AUDIT` line):

```sh
cp -a demo/out/arc demo/out/arc-bad
./build/archgen damage demo/out/arc-bad --piece 3 --mode truncate --cut 1Mi
./build/archaudit verify demo/out/arc-bad --old demo/out/old.acr \
    --sel-begin 10Mi --sel-end 30Mi --expect-recovered 3 --verbose
```

Semantics:

* One piece truncated or failing its CRC → the archive alone reconstructs
  it from parity + the intact pieces (streaming, CRC-authenticated) and
  reads back every original sample; comparison with the old reel yields no
  ranges.  `--mode corrupt` (checksum failure) and `--mode delete` behave the
  same.
* Two pieces damaged at once → the single parity cannot restore both; only
  intact pieces are trusted and the two timeline spans are reported as
  `only-left-unreadable` (or the matching class).  Whole-reel and selection
  queries mark the affected ranges exactly; adjacent damaged pieces merge
  into one maximal range and selections are clipped precisely.

The end-to-end acceptance script builds everything, checks the 74 MiB size
cap and the exact expected ranges, runs all three damage cases in separate
processes, and enforces **48 MiB** peak RSS per audit process and a wall
clock limit:

```sh
./demo/run_archive.sh [workdir]
```

On this machine it finishes in ~4 s with audit peak RSS of ~2.6 MiB.
The C++ builder API is `archcmp::ArchiveWriter` in
`include/archcmp/archive.h` (`create` / `begin_piece` / `append_samples` /
`end_piece` / `finish`); the manifest codec is `read_archive_manifest`.
Full format and trust rules: `docs/FORMAT.md` ("Split-file archive").

## The one replay command

```sh
./demo/run_replay.sh [workdir]
```

It builds the demo pair once, then runs two rounds in separate processes:

1. both reels intact,
2. the left reel's per-sample segment (8 Mi samples, 56 MiB of sample data)
   with its payload tail overwritten.

Each round opens both reels, runs the whole-reel query, then the selection
query on `[5 Mi, 13 Mi)`, checks that selection == whole ∩ selection, and
prints its own peak resident set (`VmHWM`). The script enforces **48 MiB**
per round and an **80 s** wall-clock limit and exits non-zero otherwise.
On this machine it finishes in a few seconds with peak RSS of ~2.5 MiB per
round.

## Public API

See `include/archcmp/types.h` (reading/comparison) and
`include/archcmp/writer.h` (reel construction).  `include/archcmp/archive.h`
adds the split-file archive builder/manifest API; a directory opened with
`Reel::open` is automatically treated as an `ARCM` archive.

```cpp
#include "archcmp/types.h"
using namespace archcmp;

Reel left, right;                 // one object per open reel
std::string err;
// The path may be an ACR1 file OR an ARCM archive directory.
if (left.open("reel_L.acr", &err) != Status::Ok ||
    right.open("reel_R.acr", &err) != Status::Ok) { /* ... */ }

// Archive-only verdicts after open():
left.is_archive();                // true when `left` is a split archive
left.segment_recovered(i);        // piece i was rebuilt via XOR parity
left.segment_piece_name(i);       // e.g. "piece_0003.pcm"

// Whole-reel query.  Sink receives merged runs in sample order; identical
// stretches are never reported.  Return false from the sink to stop.
auto on_diff = [](const DiffRange& d) {
    std::printf("%s [%llu,%llu)\n", diff_kind_name(d.kind),
                (unsigned long long)d.begin, (unsigned long long)d.end);
    return true;
};
ReelError cerr;
compare_whole(left, right, on_diff, &cerr);

// Selection query: exactly the whole-reel result intersected with [b,e).
compare_range(left, right, 5u<<20, 13u<<20, on_diff, &cerr);

// Random access to one reel, independent of the other.
i16 buf[4096];
left.read_samples(12345678, 4096, buf, &err);   // inside one segment
left.read_range(100, 300, big_buf, &err);        // may cross segments
```

Result classes (`DiffKind`): `Different`, `OnlyLeftUnreadable`,
`OnlyRightUnreadable`, `BothUnreadable`. `Same` is skipped. Ranges are
half-open, maximal, and merged across segment boundaries.

Per-segment trust is visible before comparing:
`reel.segment_readable(i)` and `reel.segment_problem(i)`. Unreadable
segments are reported by class, and every other segment is compared
normally; a bad directory or header fails `open()` instead.

## Reel format

Summarized in `include/archcmp/types.h`; full spec in `docs/FORMAT.md`.
Each reel is one randomly readable file with a header, a trusted directory
that gives every segment's file range and sample range, and payloads placed
anywhere in the data area. Segments tile the timeline end to end. A segment
is either literal int16 samples or silence-by-duration blocks, freely mixed
inside a segment: a literal block carries its samples, a silence block
carries only its length. Sound is checked per segment by CRC over the raw
payload and by CRC over the restored samples.

## Memory design

Nothing proportional to reel length is kept in memory:

* the directory is small (64 bytes per segment; the demo reels have 4 each),
* segment verification streams payloads through 4 KiB read buffers,
* the comparator decodes two 32768-sample windows (128 KiB total),
* random access uses a sparse per-segment mark table (16 bytes per 64 Ki
  samples, ~256 bytes per Mi even for one-record-per-sample segments).

Hence the process high-water mark stays a few MiB for 32 Mi reels, well
under the 48 MiB budget. `memory_model(left, right)` reports the static
working-set figures.

The split archive adds no proportional footprint either: piece and parity
verification stream through 64 KiB buffers, single-piece XOR recovery uses
three 64 KiB block buffers and lands in an anonymous temporary FILE (never a
full-piece buffer), and each open piece keeps one stdio handle.  The archive
audit process measured at ~2.6 MiB peak RSS for the 32 Mi / 8-piece case in
both the recovery and two-damage rounds (`demo/run_archive.sh` enforces
48 MiB).

## Independent caller

`examples/caller.cc` is a standalone program that links only
`libarchcmp.a`, opens the two reels named on its command line, issues one
whole-reel and one selection query, and prints the ranges and peak RSS:

```sh
make caller && ./build/caller demo/out/reel_L.acr demo/out/reel_R.acr
```

Either argument may instead be an `ARCM` archive directory (a damaged piece
is recovered transparently during `open()`); the caller prints the same
ranges and peak RSS.
