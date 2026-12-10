// tests/archive_tests.cc -- checks for the split-file archive (ARCM):
// layout/size budget, manifest codec, single-piece XOR recovery after
// truncation / checksum failure / deletion, two-piece degradation and exact
// range marking against the old ACR1 reel, plus the 48 MiB RSS budget.
//
// Run with ./build/archive_tests [workdir]; exits non-zero on first failure
// summary (it reports the total failure count at the end).
#include "archcmp/archive.h"
#include "archcmp/types.h"
#include "archcmp/writer.h"

#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace archcmp;

namespace {

int g_checks = 0, g_failures = 0;
std::string g_dir = "/tmp/archcmp-archive-tests";

#define CHECK(cond)                                                                 \
    do {                                                                            \
        ++g_checks;                                                                 \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

#define CHECK_EQ(a, b)                                                              \
    do {                                                                            \
        ++g_checks;                                                                 \
        auto va = (a);                                                              \
        auto vb = (b);                                                              \
        if (!(va == vb)) {                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s != %s (%lld vs %lld)\n", __FILE__, \
                         __LINE__, #a, #b, (long long)va, (long long)vb);           \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

constexpr u64 kMi = 1u << 20;
constexpr u64 kRssBudgetKb = 49152;  // 48 MiB

std::string path_for(const std::string& name) { return g_dir + "/" + name; }

// Same deterministic audio as tools/archgen.cc (splitmix64, top 16 bits).
class PcmSource {
public:
    explicit PcmSource(u64 seed) : state_(seed) {}
    i16 next() {
        u64 z = (state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        z ^= z >> 31;
        return static_cast<i16>(u16(z >> 48));
    }
private:
    u64 state_;
};

std::string sid(size_t idx) {
    char tag[32];
    std::snprintf(tag, sizeof tag, "arc-p%04zu", idx);
    std::string s(16, '\0');
    std::memcpy(s.data(), tag, std::strlen(tag));
    return s;
}

u64 dir_file_bytes(const std::string& dir) {
    u64 total = 0;
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st {};
        if (::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode)) total += u64(st.st_size);
    }
    closedir(d);
    return total;
}

void poke_byte(const std::string& path, u64 off, u8 value) {
    std::FILE* f = std::fopen(path.c_str(), "r+b");
    if (!f) { std::fprintf(stderr, "poke open failed %s\n", path.c_str()); return; }
    std::fseek(f, long(off), SEEK_SET);
    std::fwrite(&value, 1, 1, f);
    std::fclose(f);
}

void flip_byte(const std::string& path, u64 off) {
    std::FILE* f = std::fopen(path.c_str(), "r+b");
    if (!f) return;
    std::fseek(f, long(off), SEEK_SET);
    u8 b = 0;
    if (std::fread(&b, 1, 1, f) == 1) {
        b = u8(b ^ 0xFF);
        std::fseek(f, long(off), SEEK_SET);
        std::fwrite(&b, 1, 1, f);
    }
    std::fclose(f);
}

// Builds an archive with `pieces` uniform-ish boundaries [k*pitch, ...] and,
// when old_path is non-empty, the aligned classic ACR1 old reel with the same
// audio.  Returns the total timeline length.
u64 build_pair(const std::string& arc_dir, const std::string& old_path, u64 total,
               u64 pitch, u64 seed) {
    std::string err;
    ArchiveWriter aw;
    CHECK(aw.create(arc_dir, 44100, total, &err) == Status::Ok);
    if (!err.empty()) std::fprintf(stderr, "archive create: %s\n", err.c_str());
    ReelWriter rw;
    bool has_old = !old_path.empty();
    if (has_old) CHECK(rw.create(old_path, 44100, total, &err) == Status::Ok);

    PcmSource src(seed);
    std::vector<i16> chunk(32768);
    u64 t = 0;
    size_t idx = 0;
    while (t < total) {
        u64 cnt = std::min(pitch, total - t);
        std::string id = sid(idx);
        CHECK(aw.begin_piece(id, t, cnt, &err) == Status::Ok);
        if (has_old) CHECK(rw.begin_segment(id, t, cnt, &err) == Status::Ok);
        u64 done = 0;
        while (done < cnt) {
            u64 k = std::min<u64>(chunk.size(), cnt - done);
            for (u64 j = 0; j < k; ++j) chunk[size_t(j)] = src.next();
            CHECK(aw.append_samples(chunk.data(), k, &err) == Status::Ok);
            if (has_old) CHECK(rw.append_literal(chunk.data(), k, &err) == Status::Ok);
            done += k;
        }
        CHECK(aw.end_piece(&err) == Status::Ok);
        if (has_old) CHECK(rw.end_segment(&err) == Status::Ok);
        t += cnt;
        ++idx;
    }
    CHECK(aw.finish(&err) == Status::Ok);
    if (has_old) CHECK(rw.finish(&err) == Status::Ok);
    return total;
}

// Streams the whole reel through read_range in 64 KiB-sample chunks and
// compares every sample to a fresh PRNG stream.
bool check_stream_matches(const Reel& reel, u64 seed) {
    const u64 total = reel.info().total_samples;
    PcmSource src(seed);
    std::vector<i16> buf(65536);
    std::string err;
    u64 pos = 0;
    while (pos < total) {
        u64 k = std::min<u64>(buf.size(), total - pos);
        if (reel.read_range(pos, pos + k, buf.data(), &err) != Status::Ok) {
            std::fprintf(stderr, "read_range [%llu,%llu) failed: %s\n",
                         (unsigned long long)pos, (unsigned long long)(pos + k), err.c_str());
            return false;
        }
        for (u64 j = 0; j < k; ++j)
            if (buf[size_t(j)] != src.next()) {
                std::fprintf(stderr, "sample mismatch at %llu\n",
                             (unsigned long long)(pos + j));
                return false;
            }
        pos += k;
    }
    return true;
}

std::vector<DiffRange> whole_ranges(const Reel& l, const Reel& r) {
    std::vector<DiffRange> out;
    ReelError re;
    Status st = compare_whole(l, r, [&](const DiffRange& d) { out.push_back(d); return true; }, &re);
    CHECK_EQ(int(st), int(Status::Ok));
    return out;
}

u64 peak_rss_kb() {
    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
    return u64(ru.ru_maxrss);
}

// ---------------------------------------------------------------------------

void test_manifest_and_variable_pieces() {
    const std::string dir = path_for("basic/arc");
    const u64 total = 1'000'000;
    const u64 cuts[] = {300000, 250000, 450000};  // variable piece sizes
    std::string err;
    ArchiveWriter aw;
    CHECK(aw.create(dir, 48000, total, &err) == Status::Ok);
    PcmSource src(11);
    std::vector<i16> buf(16384);
    u64 t = 0;
    for (size_t i = 0; i < 3; ++i) {
        CHECK(aw.begin_piece(sid(i), t, cuts[i], &err) == Status::Ok);
        u64 done = 0;
        while (done < cuts[i]) {
            u64 k = std::min<u64>(buf.size(), cuts[i] - done);
            for (u64 j = 0; j < k; ++j) buf[size_t(j)] = src.next();
            CHECK(aw.append_samples(buf.data(), k, &err) == Status::Ok);
            done += k;
        }
        CHECK(aw.end_piece(&err) == Status::Ok);
        t += cuts[i];
    }
    CHECK(aw.finish(&err) == Status::Ok);

    ArchiveManifest man;
    CHECK(read_archive_manifest(dir, man, &err) == Status::Ok);
    CHECK_EQ(man.pieces.size(), size_t(3));
    CHECK_EQ(man.total_samples, total);
    CHECK_EQ(man.sample_rate_hz, 48000u);
    CHECK_EQ(man.parity_bytes, cuts[2] * 2);  // largest piece
    CHECK_EQ(man.pieces[0].bytes, cuts[0] * 2);
    CHECK_EQ(man.pieces[1].bytes, cuts[1] * 2);
    CHECK_EQ(man.pieces[2].bytes, cuts[2] * 2);

    Reel r;
    CHECK(r.open(dir, &err) == Status::Ok);
    CHECK(r.is_archive());
    CHECK_EQ(r.info().segments.size(), size_t(3));
    for (size_t i = 0; i < 3; ++i) {
        CHECK(r.segment_readable(i));
        CHECK(!r.segment_recovered(i));
        std::string verr;
        CHECK(verify_segment(r, i, &verr) == Status::Ok);
        if (!verr.empty()) std::fprintf(stderr, "verify: %s\n", verr.c_str());
    }
    CHECK(check_stream_matches(r, 11));
    // Random-access read_samples inside a piece still works.
    std::vector<i16> small(1234);
    CHECK(r.read_samples(500000, 1234, small.data(), &err) == Status::Ok);
    PcmSource ref(11);
    for (u64 p = 0; p < 501234; ++p) {
        i16 v = ref.next();
        if (p >= 500000) CHECK_EQ(int(small[size_t(p - 500000)]), int(v));
    }
}

void test_canonical_size_and_rss() {
    const std::string dir = path_for("canon/arc");
    const u64 total = 32 * kMi;
    const u64 pitch = 4 * kMi;
    build_pair(dir, "", total, pitch, 20261210);

    const u64 set_bytes = dir_file_bytes(dir);
    const u64 limit = 74 * kMi;  // 74 MiB
    std::printf("canonical archive set: %llu bytes (%.3f MiB), limit %llu\n",
                (unsigned long long)set_bytes, set_bytes / 1048576.0,
                (unsigned long long)limit);
    CHECK(set_bytes <= limit);

    ArchiveManifest man;
    std::string err;
    CHECK(read_archive_manifest(dir, man, &err) == Status::Ok);
    CHECK_EQ(man.pieces.size(), size_t(8));
    const u64 piece_bytes = pitch * 2;  // 8 MiB per piece
    for (size_t i = 0; i < 8; ++i) {
        CHECK_EQ(man.pieces[i].bytes, piece_bytes);
        std::string p = dir + "/" + man.pieces[i].name;
        struct stat st {};
        CHECK(::stat(p.c_str(), &st) == 0);
        CHECK_EQ(u64(st.st_size), piece_bytes);
        CHECK_EQ(man.pieces[i].timeline_start, i * pitch);
        CHECK_EQ(man.pieces[i].sample_count, pitch);
    }
    CHECK_EQ(man.parity_bytes, piece_bytes);
    struct stat pst {};
    CHECK(::stat((dir + "/" + man.parity_name).c_str(), &pst) == 0);
    CHECK_EQ(u64(pst.st_size), piece_bytes);

    Reel r;
    CHECK(r.open(dir, &err) == Status::Ok);
    for (size_t i = 0; i < 8; ++i) {
        CHECK(r.segment_readable(i));
        std::string verr;
        CHECK(verify_segment(r, i, &verr) == Status::Ok);
    }
    CHECK(check_stream_matches(r, 20261210));

    const u64 rss = peak_rss_kb();
    std::printf("canonical intact process peak RSS: %llu KiB\n", (unsigned long long)rss);
    CHECK(rss <= kRssBudgetKb);
}

void copy_archive(const std::string& src, const std::string& dst) {
    // Remove any prior destination so a re-run cannot nest the copy inside an
    // existing directory (which would leave stale damaged pieces in place).
    std::system(("rm -rf '" + dst + "'").c_str());
    std::string cmd = "cp -a '" + src + "' '" + dst + "'";
    CHECK(std::system(cmd.c_str()) == 0);
}

void test_single_damage_recovery() {
    const std::string base = path_for("single/base");
    const std::string arc = base + "/arc";
    const std::string old = base + "/old.acr";
    const u64 total = 6 * 200000ull;
    build_pair(arc, old, total, 200000, 77);

    // --- truncation of piece 2 (tail removed) ---
    {
        const std::string d = path_for("single/trunc");
        copy_archive(arc, d);
        ArchiveManifest man;
        std::string err;
        CHECK(read_archive_manifest(d, man, &err) == Status::Ok);
        const std::string p2 = d + "/" + man.pieces[2].name;
        CHECK(::truncate(p2.c_str(), off_t(man.pieces[2].bytes - 5000)) == 0);

        Reel r;
        CHECK(r.open(d, &err) == Status::Ok);
        CHECK(r.is_archive());
        for (size_t i = 0; i < 6; ++i) CHECK(r.segment_readable(i));
        CHECK(r.segment_recovered(2));
        for (size_t i = 0; i < 6; ++i)
            if (i != 2) CHECK(!r.segment_recovered(i));
        CHECK(check_stream_matches(r, 77));
        Reel oldr;
        CHECK(oldr.open(old, &err) == Status::Ok);
        CHECK(whole_ranges(r, oldr).empty());
    }

    // --- checksum failure: one flipped byte in piece 4 (length unchanged) ---
    {
        const std::string d = path_for("single/crc");
        copy_archive(arc, d);
        ArchiveManifest man;
        std::string err;
        CHECK(read_archive_manifest(d, man, &err) == Status::Ok);
        flip_byte(d + "/" + man.pieces[4].name, man.pieces[4].bytes / 2);

        Reel r;
        CHECK(r.open(d, &err) == Status::Ok);
        CHECK(r.segment_readable(4));
        CHECK(r.segment_recovered(4));
        CHECK(check_stream_matches(r, 77));
        Reel oldr;
        CHECK(oldr.open(old, &err) == Status::Ok);
        CHECK(whole_ranges(r, oldr).empty());
    }

    // --- missing piece file (delete) -> parity reconstruction ---
    {
        const std::string d = path_for("single/delete");
        copy_archive(arc, d);
        ArchiveManifest man;
        std::string err;
        CHECK(read_archive_manifest(d, man, &err) == Status::Ok);
        CHECK(std::remove((d + "/" + man.pieces[1].name).c_str()) == 0);

        Reel r;
        CHECK(r.open(d, &err) == Status::Ok);
        CHECK(r.segment_readable(1));
        CHECK(r.segment_recovered(1));
        CHECK(check_stream_matches(r, 77));
        Reel oldr;
        CHECK(oldr.open(old, &err) == Status::Ok);
        CHECK(whole_ranges(r, oldr).empty());
    }

    // --- parity-only damage: all sound pieces are still trusted directly ---
    {
        const std::string d = path_for("single/parity");
        copy_archive(arc, d);
        ArchiveManifest man;
        std::string err;
        CHECK(read_archive_manifest(d, man, &err) == Status::Ok);
        flip_byte(d + "/" + man.parity_name, 1000);

        Reel r;
        CHECK(r.open(d, &err) == Status::Ok);
        for (size_t i = 0; i < 6; ++i) {
            CHECK(r.segment_readable(i));
            CHECK(!r.segment_recovered(i));
        }
        CHECK(check_stream_matches(r, 77));
        Reel oldr;
        CHECK(oldr.open(old, &err) == Status::Ok);
        CHECK(whole_ranges(r, oldr).empty());
    }

    const u64 rss = peak_rss_kb();
    std::printf("single-damage test process peak RSS: %llu KiB\n", (unsigned long long)rss);
    CHECK(rss <= kRssBudgetKb);
}

void test_two_damage_marking() {
    const std::string base = path_for("two/base");
    const std::string arc = base + "/arc";
    const std::string old = base + "/old.acr";
    const u64 pitch = 200000;
    const u64 total = 6 * pitch;
    build_pair(arc, old, total, pitch, 91);
    std::string err;

    // Non-adjacent pieces 1 and 4 damaged.
    const std::string d = path_for("two/nonadj");
    copy_archive(arc, d);
    {
        ArchiveManifest man;
        CHECK(read_archive_manifest(d, man, &err) == Status::Ok);
        CHECK(::truncate((d + "/" + man.pieces[1].name).c_str(),
                         off_t(man.pieces[1].bytes - 1000)) == 0);
        flip_byte(d + "/" + man.pieces[4].name, man.pieces[4].bytes / 2);
    }
    Reel r;
    CHECK(r.open(d, &err) == Status::Ok);
    Reel oldr;
    CHECK(oldr.open(old, &err) == Status::Ok);
    for (size_t i = 0; i < 6; ++i)
        CHECK_EQ(int(r.segment_readable(i)), int(i != 1 && i != 4));
    CHECK(!r.segment_recovered(1) && !r.segment_recovered(4));

    std::vector<DiffRange> whole = whole_ranges(r, oldr);
    CHECK_EQ(whole.size(), size_t(2));
    if (whole.size() == 2) {
        CHECK_EQ(int(whole[0].kind), int(DiffKind::OnlyLeftUnreadable));
        CHECK_EQ(whole[0].begin, pitch);            // [200000,400000)
        CHECK_EQ(whole[0].end, 2 * pitch);
        CHECK_EQ(int(whole[1].kind), int(DiffKind::OnlyLeftUnreadable));
        CHECK_EQ(whole[1].begin, 4 * pitch);        // [800000,1000000)
        CHECK_EQ(whole[1].end, 5 * pitch);
    }

    // Explicit selection clipping.
    std::vector<DiffRange> sel;
    ReelError re;
    CHECK(compare_range(r, oldr, 250000, 950000,
                       [&](const DiffRange& x) { sel.push_back(x); return true; }, &re) ==
          Status::Ok);
    CHECK_EQ(sel.size(), size_t(2));
    if (sel.size() == 2) {
        CHECK_EQ(sel[0].begin, u64(250000));
        CHECK_EQ(sel[0].end, u64(400000));
        CHECK_EQ(sel[1].begin, u64(800000));
        CHECK_EQ(sel[1].end, u64(950000));
    }

    // Random selections must equal whole ∩ selection.
    std::mt19937 rng(123);
    for (int q = 0; q < 40; ++q) {
        std::uniform_int_distribution<u64> dist(0, total);
        u64 b = dist(rng), e = dist(rng);
        if (b > e) std::swap(b, e);
        std::vector<DiffRange> got;
        CHECK(compare_range(r, oldr, b, e,
                           [&](const DiffRange& x) { got.push_back(x); return true; }, &re) ==
              Status::Ok);
        std::vector<DiffRange> want;
        for (const DiffRange& x : whole) {
            u64 bb = std::max(x.begin, b), ee = std::min(x.end, e);
            if (bb < ee) want.push_back(DiffRange{x.kind, bb, ee});
        }
        CHECK_EQ(got.size(), want.size());
        for (size_t i = 0; i < got.size() && i < want.size(); ++i) {
            CHECK_EQ(int(got[i].kind), int(want[i].kind));
            CHECK_EQ(got[i].begin, want[i].begin);
            CHECK_EQ(got[i].end, want[i].end);
        }
    }

    // Adjacent damaged pieces merge into one maximal range across the piece
    // boundary (and the archive boundary is invisible to the comparator).
    const std::string da = path_for("two/adj");
    copy_archive(arc, da);
    {
        ArchiveManifest man;
        CHECK(read_archive_manifest(da, man, &err) == Status::Ok);
        CHECK(::truncate((da + "/" + man.pieces[2].name).c_str(),
                         off_t(man.pieces[2].bytes - 100)) == 0);
        flip_byte(da + "/" + man.pieces[3].name, man.pieces[3].bytes / 4);
    }
    Reel ra;
    CHECK(ra.open(da, &err) == Status::Ok);
    std::vector<DiffRange> wa = whole_ranges(ra, oldr);
    CHECK_EQ(wa.size(), size_t(1));
    if (wa.size() == 1) {
        CHECK_EQ(int(wa[0].kind), int(DiffKind::OnlyLeftUnreadable));
        CHECK_EQ(wa[0].begin, 2 * pitch);
        CHECK_EQ(wa[0].end, 4 * pitch);
    }

    // One sound piece + the parity both damaged: the piece cannot be restored
    // and is marked; intact pieces still compare.
    const std::string dp = path_for("two/parity");
    copy_archive(arc, dp);
    {
        ArchiveManifest man;
        CHECK(read_archive_manifest(dp, man, &err) == Status::Ok);
        flip_byte(dp + "/" + man.parity_name, 50);
        CHECK(::truncate((dp + "/" + man.pieces[0].name).c_str(),
                         off_t(man.pieces[0].bytes - 7)) == 0);
    }
    Reel rp;
    CHECK(rp.open(dp, &err) == Status::Ok);
    CHECK(!rp.segment_readable(0));
    for (size_t i = 1; i < 6; ++i) CHECK(rp.segment_readable(i));
    std::vector<DiffRange> wp = whole_ranges(rp, oldr);
    CHECK_EQ(wp.size(), size_t(1));
    if (wp.size() == 1) {
        CHECK_EQ(int(wp[0].kind), int(DiffKind::OnlyLeftUnreadable));
        CHECK_EQ(wp[0].begin, u64(0));
        CHECK_EQ(wp[0].end, pitch);
    }

    const u64 rss = peak_rss_kb();
    std::printf("two-damage test process peak RSS: %llu KiB\n", (unsigned long long)rss);
    CHECK(rss <= kRssBudgetKb);
}

void test_manifest_and_path_failures() {
    const std::string arc = path_for("fail/arc");
    build_pair(arc, "", 200000, 200000, 5);

    // Tampered manifest -> open fails at container level.
    const std::string badm = path_for("fail/badmanifest");
    copy_archive(arc, badm);
    poke_byte(badm + "/" + kArchiveManifestName, 20, u8(0x00));
    Reel r;
    std::string err;
    CHECK(r.open(badm, &err) == Status::FormatError);

    // Missing directory -> IoError.
    Reel r2;
    CHECK(r2.open(path_for("fail/does-not-exist"), &err) == Status::IoError);

    // The dispatcher still opens a classic ACR1 file.
    const std::string old = path_for("fail/old.acr");
    build_pair(path_for("fail/oldarc-unused"), old, 200000, 200000, 5);
    Reel r3;
    CHECK(r3.open(old, &err) == Status::Ok);
    CHECK(!r3.is_archive());
    CHECK_EQ(r3.info().segments.size(), size_t(1));

    // Writer argument validation.
    ArchiveWriter aw;
    CHECK(aw.create(path_for("fail/w"), 44100, 100, &err) == Status::Ok);
    CHECK(aw.begin_piece("too-short", 0, 100, &err) != Status::Ok);  // id != 16
    std::string id16(16, 'x');
    CHECK(aw.begin_piece(id16, 50, 50, &err) != Status::Ok);       // gap in chain
    CHECK(aw.begin_piece(id16, 0, 0, &err) != Status::Ok);         // zero count
    aw.abort();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) g_dir = argv[1];
    // The suite builds directory trees and copies archives; start from a clean
    // work dir so repeated runs (e.g. via `make test`) are idempotent.
    std::system(("rm -rf " + g_dir + " && mkdir -p " + g_dir).c_str());

    test_manifest_and_variable_pieces();
    test_canonical_size_and_rss();
    test_single_damage_recovery();
    test_two_damage_marking();
    test_manifest_and_path_failures();

    std::printf("archive tests: %d checks, %d failures; final peak RSS %llu KiB\n",
                g_checks, g_failures, (unsigned long long)peak_rss_kb());
    return g_failures ? 1 : 0;
}
