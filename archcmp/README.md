# archcmp — archival reel comparison library

A C++17 library for an audio-review workstation. It opens two local reels
(two digital transcriptions of the same master) and reports where their
sound differs, sample-aligned, over the whole reel or a chosen selection.
It is designed to be called in-process from the workstation.

## Build

```sh
make            # build/libarchcmp.a, build/reelgen, build/reelcmp,
                # build/reelinfo, build/replay
make test       # unit + randomized differential tests
make demo       # the replay command (see below)
```

Only the C++ standard library is needed. No third-party dependencies.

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
`include/archcmp/writer.h` (reel construction).

```cpp
#include "archcmp/types.h"
using namespace archcmp;

Reel left, right;                 // one object per open reel
std::string err;
if (left.open("reel_L.acr", &err) != Status::Ok ||
    right.open("reel_R.acr", &err) != Status::Ok) { /* ... */ }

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

## Independent caller

`examples/caller.cc` is a standalone program that links only
`libarchcmp.a`, opens the two reels named on its command line, issues one
whole-reel and one selection query, and prints the ranges and peak RSS:

```sh
make caller && ./build/caller demo/out/reel_L.acr demo/out/reel_R.acr
```
