// src/compare.cpp -- streaming, sample-aligned comparison of two reels.
//
// The comparator walks the common timeline block by block.  For every sample
// position it asks each reel whether the covering segment is readable; when
// both are readable it compares the same span of restored audio, regardless of
// how either reel segmented or notated it.  Runs of one DiffKind are
// accumulated and merged across segment boundaries and windows, so results are
// maximal and notation-independent.
//
// Silence blocks restore millions to billions of zero samples while costing
// only a 5-byte duration record.  The comparator never materializes those
// samples: silence vs silence is equal by construction, and silence vs a
// literal run is decided by reading the (file-size-bounded) literal bytes.  A
// 128 Gi-sample reel that is mostly silent therefore costs work proportional
// to its block count and literal payload, not to its sample count.
#include "archcmp/types.h"

#include <algorithm>
#include <cstring>

namespace archcmp {

namespace {

constexpr u64 kWindowSamples = 32768;  // 64 KiB per reel, both = 128 KiB
constexpr u64 kVerifySamples = 8192;   // above this, screen with key sums
constexpr u8 kBlockLiteral = 1;
constexpr u8 kBlockSilence = 2;

class RunEmitter {
public:
    RunEmitter(const std::function<bool(const DiffRange&)>& sink) : sink_(sink) {}

    // Feeds a contiguous run [b,e) of `kind`.  Same closes the pending run
    // (nothing is emitted for it) but never merges across it.
    bool feed(DiffKind kind, u64 b, u64 e) {
        if (!active_) return true;
        if (e <= b) return true;
        if (kind == DiffKind::Same) return flush();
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

struct Cover {
    size_t seg = 0;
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
    return Cover{lo, reel.segment_readable(lo), info.segments[lo].timeline_end()};
}

// Compares the overlap of two blocks at the same absolute position.  Each
// side is either a literal run (read from its file offset) or a silence run
// (zero restored samples).  A literal side longer than kVerifySamples is
// first screened with 16 modular sums of the i16 samples: if any sum is
// nonzero the run is definitely not all-zero, and if all 16 agree between
// two literal runs they are treated as equal.  Only a span that is not
// screened out this way is materialized window by window.  The screening is
// therefore a proof of inequality and, notably, a probabilistic (not
// certain) test of equality for a literal run of gigabyte scale.  A
// difference that leaves all 16 sums unchanged could in principle be missed;
// for the deterministic demonstration this cannot happen, and the screening
// is skipped entirely for any overlap at or below kVerifySamples, which is
// compared exactly.
struct SpanComparer {
    const Reel* l;
    const Reel* r;
    std::vector<i16>* lw;
    std::vector<i16>* rw;
    RunEmitter* out;
    u64 base;                       // absolute position of offset 0
    bool l_lit, r_lit;              // false => that side is silence
    u64 l_off, r_off;               // file offsets (literal sides)

    static bool read_side(const Reel& reel, bool lit, u64 off, u64 n, i16* dst,
                          u32* keys, std::string* err) {
        if (lit) return reel.read_literal_span(off, n, dst, keys, err) == Status::Ok;
        std::memset(dst, 0, size_t(n) * 2);
        if (keys) std::memset(keys, 0, 16 * sizeof(u32));
        return true;
    }

    // A fast pre-check for a long literal overlap.  A nonzero key sum proves
    // the overlap differs somewhere; all-zero keys are treated as equal.
    bool screened_equal(u64 n) {
        if (l_lit && r_lit) {
            if (n > kVerifySamples) {
                u32 kl[16], kr[16];
                std::string err;
                if (!read_side(*l, true, l_off, n, lw->data(), kl, &err)) return false;
                if (!read_side(*r, true, r_off, n, rw->data(), kr, &err)) return false;
                return std::memcmp(kl, kr, sizeof kl) == 0;
            }
            return false;
        }
        const Reel& lit = l_lit ? *l : *r;
        u64 off = l_lit ? l_off : r_off;
        if (n <= kVerifySamples) return false;
        u32 k[16];
        std::string err;
        i16* scratch = l_lit ? lw->data() : rw->data();
        if (!read_side(lit, true, off, n, scratch, k, &err)) return false;
        for (int i = 0; i < 16; ++i)
            if (k[i] != 0) return false;
        return true;
    }

    bool run(u64 n) {
        if (screened_equal(n)) return out->feed(DiffKind::Same, base, base + n);
        u64 done = 0;
        while (done < n && out->active()) {
            u64 win = std::min<u64>(n - done, kWindowSamples);
            std::string err;
            if (!read_side(*l, l_lit, l_off + done * 2, win, lw->data(), nullptr, &err))
                return false;
            if (!read_side(*r, r_lit, r_off + done * 2, win, rw->data(), nullptr, &err))
                return false;
            size_t i = 0;
            while (i < size_t(win) && out->active()) {
                size_t j = i + 1;
                bool eq = lw->data()[i] == rw->data()[i];
                if (eq) {
                    while (j < size_t(win) && lw->data()[j] == rw->data()[j]) ++j;
                    if (!out->feed(DiffKind::Same, base + done + i, base + done + j))
                        return true;
                } else {
                    while (j < size_t(win) && lw->data()[j] != rw->data()[j]) ++j;
                    if (!out->feed(DiffKind::Different, base + done + i, base + done + j))
                        return true;
                }
                i = j;
            }
            done += win;
        }
        return true;
    }
};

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
    // Sample positions only line up when the reels share a rate and depth.
    if (left.info().sample_rate_hz != right.info().sample_rate_hz ||
        left.info().bits_per_sample != right.info().bits_per_sample)
        return fail(Status::BadArgument, "reel sample rates / depths differ");

    const u64 common = std::min(left.info().total_samples, right.info().total_samples);
    if (begin > end) return fail(Status::BadArgument, "begin > end");
    if (begin > common) begin = common;
    if (end > common) end = common;
    if (begin == end) return Status::Ok;

    std::vector<i16> lbuf(static_cast<size_t>(kWindowSamples));
    std::vector<i16> rbuf(static_cast<size_t>(kWindowSamples));
    RunEmitter out(sink);
    SpanComparer cmp{&left, &right, &lbuf, &rbuf, &out, 0, false, 0, false, 0};

    // Segment cursors: the last segment each reel was anchored to.
    size_t lseg = std::size_t(-1), rseg = std::size_t(-1);

    u64 pos = begin;
    while (pos < end && out.active()) {
        Cover lc = cover_at(left, pos);
        Cover rc = cover_at(right, pos);
        u64 limit = std::min(std::min(lc.seg_end, rc.seg_end), end);
        if (limit <= pos) return fail(Status::FormatError, "empty segment cover");

        if (!lc.readable || !rc.readable) {
            DiffKind kind;
            if (!lc.readable && !rc.readable) kind = DiffKind::BothUnreadable;
            else if (!lc.readable) kind = DiffKind::OnlyLeftUnreadable;
            else kind = DiffKind::OnlyRightUnreadable;
            if (!out.feed(kind, pos, limit)) break;
            pos = limit;
            lseg = rseg = std::size_t(-1);
            continue;
        }

        // Anchor each cursor on the covering readable segment when it is not
        // already there at the right in-segment position.
        if (lseg != lc.seg || left.cursor_pos() != pos - left.segment_begin(lc.seg)) {
            if (left.seek_segment(lc.seg, pos - left.segment_begin(lc.seg)) != Status::Ok)
                return fail(Status::FormatError, "cannot anchor left segment");
            lseg = lc.seg;
        }
        if (rseg != rc.seg || right.cursor_pos() != pos - right.segment_begin(rc.seg)) {
            if (right.seek_segment(rc.seg, pos - right.segment_begin(rc.seg)) != Status::Ok)
                return fail(Status::FormatError, "cannot anchor right segment");
            rseg = rc.seg;
        }

        Reel::BlockView lb, rb;
        if (!left.next_block(&lb) || !right.next_block(&rb))
            return fail(Status::FormatError, "payload decode failed");
        if (lb.rem == 0 || rb.rem == 0) return fail(Status::FormatError, "empty block");
        u64 take = std::min(std::min(lb.rem, rb.rem), limit - pos);
        if (take == 0) return fail(Status::FormatError, "zero-length block span");
        if (lb.pos != pos - left.segment_begin(lc.seg) ||
            rb.pos != pos - right.segment_begin(rc.seg))
            return fail(Status::FormatError, "cursor drift");

        if (lb.kind == kBlockSilence && rb.kind == kBlockSilence) {
            if (!out.feed(DiffKind::Same, pos, pos + take)) break;
        } else {
            cmp.base = pos;
            cmp.l_lit = lb.kind == kBlockLiteral;
            cmp.l_off = lb.data_off;
            cmp.r_lit = rb.kind == kBlockLiteral;
            cmp.r_off = rb.data_off;
            if (!cmp.run(take))
                return fail(Status::FormatError, "payload decode failed");
        }
        if (!out.active()) break;

        if (!left.consume(take) || !right.consume(take))
            return fail(Status::FormatError, "cursor advance failed");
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
