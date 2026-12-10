// tools/archgen.cc -- build and damage split-file archives (ARCM).
//
// Usage:
//   archgen gen <archive-dir> [--total N] [--piece N] [--rate HZ]
//                             [--seed S] [--old <old-reel.acr>]
//   archgen damage <archive-dir> --piece K
//                             --mode truncate|corrupt|delete
//                             [--cut N] [--offset N] [--length N]
//
// `gen` writes the canonical delivery: Ntotal mono 16-bit arbitrary samples
// split into pieces of N samples each (defaults: 32 Mi samples, 4 Mi per
// piece -> 8 x 8 MiB PCM pieces + one 8 MiB XOR parity + manifest).  With
// --old it additionally writes the classic single-file ACR1 reel carrying the
// identical audio and the same segment boundaries, so the audit process can
// compare the damaged archive against the old reel.
//
// Counts accept plain integers or K/M/G and Ki/Mi/Gi suffixes (e.g. 4Mi).
#include "archcmp/archive.h"
#include "archcmp/writer.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace archcmp;

namespace {

constexpr u64 kMi = 1u << 20;
constexpr u64 kDefaultTotal = 32 * kMi;
constexpr u64 kDefaultPiece = 4 * kMi;
constexpr u32 kDefaultRate = 44100;
constexpr u64 kDefaultSeed = 20261210ULL;

u64 parse_count(const char* s) {
    std::string t = s;
    u64 mult = 1;
    if (!t.empty()) {
        char last = t.back();
        if (last == 'K' || last == 'k') { mult = 1000; t.pop_back(); }
        else if (last == 'M') { mult = 1000000; t.pop_back(); }
        else if (last == 'G') { mult = 1000000000ULL; t.pop_back(); }
        else if (last == 'i') {
            // e.g. "4Mi": strip the trailing i and interpret the preceding
            // letter as binary.
            t.pop_back();
            if (!t.empty()) {
                char b = t.back();
                if (b == 'K' || b == 'k') { mult = 1u << 10; t.pop_back(); }
                else if (b == 'M') { mult = 1u << 20; t.pop_back(); }
                else if (b == 'G') { mult = 1u << 30; t.pop_back(); }
            }
        }
    }
    char* end = nullptr;
    unsigned long long v = std::strtoull(t.c_str(), &end, 0);
    if (end == t.c_str() || *end != '\0') {
        std::fprintf(stderr, "bad count: %s\n", s);
        std::exit(2);
    }
    return u64(v) * mult;
}

std::string piece_id(size_t idx) {
    char tag[32];
    std::snprintf(tag, sizeof tag, "arc-p%04zu", idx);
    std::string id(16, '\0');
    std::memcpy(id.data(), tag, std::strlen(tag));
    return id;
}

// Deterministic arbitrary 16-bit audio (splitmix64), reproducible across the
// archive and the optional old reel.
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

struct GenOptions {
    std::string dir;
    u64 total = kDefaultTotal;
    u64 piece = kDefaultPiece;
    u32 rate = kDefaultRate;
    u64 seed = kDefaultSeed;
    std::string old_path;
};

int cmd_gen(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: archgen gen <archive-dir> [options]\n");
        return 2;
    }
    GenOptions o;
    o.dir = argv[1];
    for (int i = 2; i < argc; ++i) {
        auto need = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", flag); std::exit(2); }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--total")) o.total = parse_count(need("--total"));
        else if (!std::strcmp(argv[i], "--piece")) o.piece = parse_count(need("--piece"));
        else if (!std::strcmp(argv[i], "--rate")) o.rate = u32(std::strtoul(need("--rate"), nullptr, 10));
        else if (!std::strcmp(argv[i], "--seed")) o.seed = std::strtoull(need("--seed"), nullptr, 0);
        else if (!std::strcmp(argv[i], "--old")) o.old_path = need("--old");
        else { std::fprintf(stderr, "gen: bad arg %s\n", argv[i]); return 2; }
    }
    if (o.piece == 0 || o.total == 0 || o.rate == 0) {
        std::fprintf(stderr, "total, piece and rate must be non-zero\n");
        return 2;
    }

    ArchiveWriter aw;
    std::string err;
    if (aw.create(o.dir, o.rate, o.total, &err) != Status::Ok) {
        std::fprintf(stderr, "archive create: %s\n", err.c_str());
        return 1;
    }
    ReelWriter rw;
    bool have_old = !o.old_path.empty();
    if (have_old && rw.create(o.old_path, o.rate, o.total, &err) != Status::Ok) {
        std::fprintf(stderr, "old reel create: %s\n", err.c_str());
        return 1;
    }

    PcmSource src(o.seed);
    std::vector<i16> chunk(32768);
    u64 t = 0;
    size_t idx = 0;
    while (t < o.total) {
        u64 cnt = std::min(o.piece, o.total - t);
        const std::string id = piece_id(idx);
        if (aw.begin_piece(id, t, cnt, &err) != Status::Ok) {
            std::fprintf(stderr, "begin piece %zu: %s\n", idx, err.c_str());
            return 1;
        }
        if (have_old && rw.begin_segment(id, t, cnt, &err) != Status::Ok) {
            std::fprintf(stderr, "old begin segment %zu: %s\n", idx, err.c_str());
            return 1;
        }
        u64 done = 0;
        while (done < cnt) {
            u64 k = std::min<u64>(chunk.size(), cnt - done);
            for (u64 j = 0; j < k; ++j) chunk[size_t(j)] = src.next();
            if (aw.append_samples(chunk.data(), k, &err) != Status::Ok) {
                std::fprintf(stderr, "archive append: %s\n", err.c_str());
                return 1;
            }
            if (have_old && rw.append_literal(chunk.data(), k, &err) != Status::Ok) {
                std::fprintf(stderr, "old append: %s\n", err.c_str());
                return 1;
            }
            done += k;
        }
        if (aw.end_piece(&err) != Status::Ok) {
            std::fprintf(stderr, "end piece %zu: %s\n", idx, err.c_str());
            return 1;
        }
        if (have_old && rw.end_segment(&err) != Status::Ok) {
            std::fprintf(stderr, "old end segment %zu: %s\n", idx, err.c_str());
            return 1;
        }
        std::fprintf(stderr, "piece %zu: timeline [%llu,%llu) %llu samples\n", idx,
                     (unsigned long long)t, (unsigned long long)(t + cnt),
                     (unsigned long long)cnt);
        t += cnt;
        ++idx;
    }

    if (aw.finish(&err) != Status::Ok) {
        std::fprintf(stderr, "archive finish: %s\n", err.c_str());
        return 1;
    }
    if (have_old && rw.finish(&err) != Status::Ok) {
        std::fprintf(stderr, "old reel finish: %s\n", err.c_str());
        return 1;
    }

    // Report the delivered set size (sum of regular file bytes).
    u64 set_bytes = 0;
    ArchiveManifest man;
    if (read_archive_manifest(o.dir, man, &err) == Status::Ok) {
        auto add = [&](const std::string& name) {
            struct stat st {};
            if (::stat((o.dir + "/" + name).c_str(), &st) == 0) set_bytes += u64(st.st_size);
        };
        for (const auto& p : man.pieces) add(p.name);
        add(man.parity_name);
        add(kArchiveManifestName);
    }
    std::printf("GEN dir=%s pieces=%zu total_samples=%llu piece_samples=%llu "
                "set_bytes=%llu limit_74MiB=%lld old=%s\n",
                o.dir.c_str(), idx, (unsigned long long)o.total,
                (unsigned long long)o.piece, (unsigned long long)set_bytes,
                (long long)(74 * kMi), have_old ? o.old_path.c_str() : "-");
    return 0;
}

int cmd_damage(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: archgen damage <archive-dir> --piece K --mode "
                             "truncate|corrupt|delete [options]\n");
        return 2;
    }
    std::string dir = argv[1];
    int piece = -1;
    std::string mode;
    u64 cut = 0, offset = 0, length = 4096;
    bool have_cut = false, have_offset = false, have_length = false;
    for (int i = 2; i < argc; ++i) {
        auto need = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", flag); std::exit(2); }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--piece")) piece = int(std::strtol(need("--piece"), nullptr, 10));
        else if (!std::strcmp(argv[i], "--mode")) mode = need("--mode");
        else if (!std::strcmp(argv[i], "--cut")) { cut = parse_count(need("--cut")); have_cut = true; }
        else if (!std::strcmp(argv[i], "--offset")) { offset = parse_count(need("--offset")); have_offset = true; }
        else if (!std::strcmp(argv[i], "--length")) { length = parse_count(need("--length")); have_length = true; }
        else { std::fprintf(stderr, "damage: bad arg %s\n", argv[i]); return 2; }
    }
    if (piece < 0 || mode.empty()) {
        std::fprintf(stderr, "damage requires --piece K and --mode\n");
        return 2;
    }
    ArchiveManifest man;
    std::string err;
    if (read_archive_manifest(dir, man, &err) != Status::Ok) {
        std::fprintf(stderr, "damage: manifest: %s\n", err.c_str());
        return 1;
    }
    if (size_t(piece) >= man.pieces.size()) {
        std::fprintf(stderr, "piece %d out of range (0..%zu)\n", piece, man.pieces.size() - 1);
        return 2;
    }
    const ArchiveManifest::Piece& p = man.pieces[size_t(piece)];
    const std::string path = dir + "/" + p.name;

    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        std::fprintf(stderr, "cannot stat %s\n", path.c_str());
        return 1;
    }
    const u64 size = u64(st.st_size);

    if (mode == "delete") {
        if (std::remove(path.c_str()) != 0) {
            std::fprintf(stderr, "remove %s failed\n", path.c_str());
            return 1;
        }
        std::printf("DAMAGE delete piece=%d name=%s\n", piece, p.name.c_str());
        return 0;
    }

    if (mode == "truncate") {
        u64 remove = have_cut ? cut : size / 2;
        if (remove > size) {
            std::fprintf(stderr, "cut %llu exceeds file size %llu\n",
                         (unsigned long long)remove, (unsigned long long)size);
            return 2;
        }
        u64 new_size = size - remove;
        if (::truncate(path.c_str(), off_t(new_size)) != 0) {
            std::fprintf(stderr, "truncate %s to %llu failed: %s\n", path.c_str(),
                         (unsigned long long)new_size, std::strerror(errno));
            return 1;
        }
        std::printf("DAMAGE truncate piece=%d name=%s size %llu -> %llu (removed %llu)\n",
                    piece, p.name.c_str(), (unsigned long long)size,
                    (unsigned long long)new_size, (unsigned long long)remove);
        return 0;
    }

    if (mode == "corrupt") {
        u64 off = have_offset ? offset : size / 2;
        u64 len = have_length ? length : std::min<u64>(4096, size);
        if (off >= size) {
            std::fprintf(stderr, "corrupt offset %llu past EOF %llu\n",
                         (unsigned long long)off, (unsigned long long)size);
            return 2;
        }
        len = std::min<u64>(len, size - off);
        std::FILE* f = std::fopen(path.c_str(), "r+b");
        if (!f) { std::fprintf(stderr, "open %s for corruption failed\n", path.c_str()); return 1; }
        if (std::fseek(f, long(off), SEEK_SET) != 0) { std::fclose(f); return 1; }
        std::vector<u8> buf(len);
        for (u64 i = 0; i < len; ++i)
            buf[size_t(i)] = u8(0xA5u ^ (u32(i) * 31u) ^ u32(piece * 73u));
        // Guarantee at least one byte actually changes (flip the first byte).
        u8 orig = 0;
        if (std::fread(&orig, 1, 1, f) != 1) { std::fclose(f); return 1; }
        if (buf[0] == orig) buf[0] = u8(orig ^ 0xFFu);
        if (std::fseek(f, long(off), SEEK_SET) != 0 ||
            std::fwrite(buf.data(), 1, buf.size(), f) != buf.size()) {
            std::fclose(f);
            std::fprintf(stderr, "corruption write failed\n");
            return 1;
        }
        std::fclose(f);
        std::printf("DAMAGE corrupt piece=%d name=%s offset=%llu length=%llu\n", piece,
                    p.name.c_str(), (unsigned long long)off, (unsigned long long)len);
        return 0;
    }

    std::fprintf(stderr, "unknown mode %s (use truncate|corrupt|delete)\n", mode.c_str());
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage:\n"
                     "  %s gen <archive-dir> [--total N] [--piece N] [--rate HZ] "
                     "[--seed S] [--old <old.acr>]\n"
                     "  %s damage <archive-dir> --piece K --mode truncate|corrupt|delete "
                     "[--cut N] [--offset N] [--length N]\n",
                     argv[0], argv[0]);
        return 2;
    }
    if (!std::strcmp(argv[1], "gen")) return cmd_gen(argc - 1, argv + 1);
    if (!std::strcmp(argv[1], "damage")) return cmd_damage(argc - 1, argv + 1);
    std::fprintf(stderr, "unknown subcommand %s\n", argv[1]);
    return 2;
}
