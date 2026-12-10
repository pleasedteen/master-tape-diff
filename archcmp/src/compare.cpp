// src/compare.cpp -- streaming, sample-aligned comparison of two reels.
//
// The comparator walks the common timeline in bounded windows.  For every
// position it asks each reel whether the covering segment is readable; when
// both are readable it decodes the same window from both files and compares
// sample by sample.  Runs of one DiffKind are accumulated and merged,
// independently of where segment boundaries fall, so neither segmentation
// nor the literal/silence notation of either reel can affect the result.
#include "archcmp/types.h"

#include <algorithm>
#include <cstring>

namespace archcmp {

namespace {

// Samples decoded per window per reel.  32768 samples = 64 KiB per reel, so
// both windows together are 128 KiB regardless of reel length.
constexpr u64 kWindowSamples = 32768;

class RunEmitter {
public:
    RunEmitter(const std::function<bool(const DiffRange&)>& sink) : sink_(sink) {}

    // Feed a contiguous run [b,e) of `kind`.  Kind::Same closes the current
    // run (nothing is emitted for it) but never merges across it.
    bool feed(DiffKind kind, u64 b, u64 e) {
        if (!active_) return true;
        if (e <= b) return true;
        if (kind == DiffKind::Same) {
            return flush();
        }
        if (pending_ && pending_kind_ == kind && pending_end_ == b) {
            pending_end_ = e;
            return true;
        }
        if (!flush()) return false;
        pending_ = true;
        pending_kind_ = kind;
        pending_begin_ = b;
        pending_end_ = e;
        return true;
    }

    bool flush() {
        if (!pending_) return true;
        DiffRange r{pending_kind_, pending_begin_, pending_end_};
        pending_ = false;
        active_ = sink_(r);
        return active_;
    }
    bool active() const { return active_; }

private:
    const std::function<bool(const DiffRange&)>& sink_;
    bool active_ = true;
    bool pending_ = false;
    DiffKind pending_kind_ = DiffKind::Same;
    u64 pending_begin_ = 0, pending_end_ = 0;
};

// Readability of the sample at `pos` in one reel, and the end of the
// segment covering it.
struct Cover {
    bool readable = false;
    u64 seg_end = 0;   // end of covering segment (<= total)
};

Cover cover_at(const Reel& reel, u64 pos) {
    const ReelInfo& info = reel.info();
    size_t lo = 0, hi = info.segments.size();
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (info.segments[mid].timeline_start <= pos)
            lo = mid;
        else
            hi = mid;
    }
    const Segment& s = info.segments[lo];
    return Cover{reel.segment_readable(lo), s.timeline_end()};
}

}  // namespace

Status compare_range(const Reel& left, const Reel& right, u64 begin, u64 end,
                     const std::function<bool(const DiffRange&)>& sink,
                     ReelError* err) {
    if (err) *err = ReelError{};
    auto fail = [&](Status s, const char* msg) {
        if (err) *err = ReelError{s, msg};
        return s;
    };
    if (!left.is_open() || !right.is_open() || !sink)
        return fail(Status::BadArgument, "need two open reels and a sink");
    // Sample positions only line up when the workstations' reels share a rate.
    if (left.info().sample_rate_hz != right.info().sample_rate_hz ||
        left.info().bits_per_sample != right.info().bits_per_sample)
        return fail(Status::BadArgument, "reel sample rates / depths differ");

    const u64 common = std::min(left.info().total_samples, right.info().total_samples);
    if (begin > end) return fail(Status::BadArgument, "begin > end");
    if (begin > common) begin = common;
    if (end > common) end = common;
    if (begin == end) return Status::Ok;

    // Window buffers: the only sizable allocations in the comparator.
    std::vector<i16> lbuf(static_cast<size_t>(kWindowSamples));
    std::vector<i16> rbuf(static_cast<size_t>(kWindowSamples));
    RunEmitter out(sink);

    u64 pos = begin;
    while (pos < end && out.active()) {
        Cover lc = cover_at(left, pos);
        Cover rc = cover_at(right, pos);
        u64 limit = std::min(std::min(lc.seg_end, rc.seg_end), end);
        if (limit <= pos) return fail(Status::FormatError, "empty segment cover");
        u64 avail = limit - pos;

        if (!lc.readable || !rc.readable) {
            DiffKind kind;
            if (!lc.readable && !rc.readable) kind = DiffKind::BothUnreadable;
            else if (!lc.readable) kind = DiffKind::OnlyLeftUnreadable;
            else kind = DiffKind::OnlyRightUnreadable;
            if (!out.feed(kind, pos, limit)) break;
            pos = limit;
            continue;
        }

        // Both readable: compare in windows.
        u64 take = std::min(avail, kWindowSamples);
        std::string rerr;
        if (left.read_range(pos, pos + take, lbuf.data(), &rerr) != Status::Ok)
            return fail(Status::FormatError, rerr.c_str());
        if (right.read_range(pos, pos + take, rbuf.data(), &rerr) != Status::Ok)
            return fail(Status::FormatError, rerr.c_str());

        // Emit runs of Same/Different inside the window.  A cheap equality
        // scan handles the overwhelmingly common all-equal case first.
        size_t i = 0;
        while (i < size_t(take) && out.active()) {
            size_t j = i + 1;
            bool eq = lbuf[i] == rbuf[i];
            if (eq) {
                while (j < size_t(take) && lbuf[j] == rbuf[j]) ++j;
                if (!out.feed(DiffKind::Same, pos + i, pos + j)) return Status::Ok;
            } else {
                while (j < size_t(take) && lbuf[j] != rbuf[j]) ++j;
                if (!out.feed(DiffKind::Different, pos + i, pos + j)) return Status::Ok;
            }
            i = j;
        }
        pos += take;
    }
    out.flush();
    return Status::Ok;
}

Status compare_whole(const Reel& left, const Reel& right,
                     const std::function<bool(const DiffRange&)>& sink,
                     ReelError* err) {
    u64 common = std::min(left.info().total_samples, right.info().total_samples);
    return compare_range(left, right, 0, common, sink, err);
}

}  // namespace archcmp
