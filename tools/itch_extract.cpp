// Read one Nasdaq TotalView-ITCH 5.0 day (or a prefix ending at a record
// boundary). Input is decompressed, with big-endian uint16 length prefixes.
// Output: little-endian uint64 global record number (1-based), uint16 length,
// then the unchanged ITCH message. Discard the output on any nonzero exit.
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <unordered_set>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {
using namespace std;
using Byte = unsigned char;
static_assert(endian::native == endian::little);
constexpr uint64_t second = 1000000000ULL, quarter = 900 * second;
void check(bool ok, const char* msg) { if (!ok) throw runtime_error(msg); }
uint16_t be16(const Byte* p) { return static_cast<uint16_t>(p[0] * 256u + p[1]); }
uint64_t symbol(const Byte* p) {
    uint64_t key;
    memcpy(&key, p, 8);
    return key;
}

// Nasdaq NQTVITCHSpecification, message formats 1.1-1.8. The symbol column,
// when present, must agree with the directory entry for the stock locate.
struct Layout { Byte type, length, stock; };
constexpr auto formats = [] {
    array<Layout, 256> table{};
    for (auto entry : {
        Layout{'S',12,0}, {'R',39,11}, {'H',25,11}, {'Y',20,11}, {'L',26,15},
        {'V',35,0}, {'W',12,0}, {'K',28,11}, {'J',35,11}, {'h',21,11},
        {'A',36,24}, {'F',40,24}, {'E',31,0}, {'C',36,0}, {'X',23,0},
        {'D',19,0}, {'U',35,0}, {'P',44,24}, {'Q',40,19}, {'B',19,0},
        {'I',50,28}, {'N',20,11}, {'O',48,11}
    }) table[entry.type] = entry;
    return table;
}();

struct Extractor {
    unordered_set<uint64_t> requested, registered;
    uint64_t directory[65536]{};
    bool wanted[65536]{};
    size_t found = 0;
    uint64_t offset = 0, records = 0, selected = 0;
    uint64_t latest = 0, last = 0, next_report = 0;

    void report(const char* label) const {
        const unsigned sec = static_cast<unsigned>(latest / second);
        fprintf(stderr, "%s offset=%llu messages=%llu selected=%llu "
                "latest_et=%02u:%02u:%02u.%09llu latest_ns=%llu last_ns=%llu\n",
                label, offset, records, selected, sec / 3600, sec / 60 % 60,
                sec % 60, latest % second, latest, last);
        fflush(stderr);
    }

    void message(const Byte* m, uint16_t n) {
        auto f = formats[*m];
        check(f.length && n == f.length, "unrecognized type or incorrect ITCH length");
        uint16_t loc = be16(m + 1);
        if (*m == 'R') {
            uint64_t key = symbol(m + 11);
            check(loc && key && key != 0x2020202020202020ULL, "invalid directory record");
            check(!directory[loc] || directory[loc] == key, "stock locate was reassigned");
            if (!directory[loc]) {
                check(registered.insert(key).second, "symbol assigned to multiple locates");
                directory[loc] = key;
                if (requested.contains(key)) {
                    wanted[loc] = true;
                    ++found;
                    fprintf(stderr, "symbol=%.8s locate=%u\n", reinterpret_cast<const char*>(m + 11), loc);
                }
            }
        } else if (*m == 'S' || *m == 'V' || *m == 'W') {
            check(!loc, "market-wide message with nonzero locate");
        } else if (loc || *m != 'K') { // IPO quoting updates can have locate zero.
            check(directory[loc] != 0, "stock locate used before directory entry");
            check(!f.stock || symbol(m + f.stock) == directory[loc], "symbol/locate mismatch");
        }
        last = (uint64_t(be16(m + 5)) << 32) | (uint64_t(be16(m + 7)) << 16) | be16(m + 9);
        check(last < 86400 * second, "invalid time of day");
        if (last > latest) latest = last;
        ++records;
        if (wanted[loc]) {
            check(fwrite(&records, 8, 1, stdout) && fwrite(&n, 2, 1, stdout) &&
                  fwrite(m, n, 1, stdout), "stdout write failed");
            ++selected;
        }
        offset += n + 2u;
        if (latest >= next_report) {
            report("progress");
            next_report = (latest / quarter + 1) * quarter;
        }
    }

    void run(bool prefix) {
        static Byte input[1 << 20];
        size_t remaining = 0;
        for (;;) {
            size_t size = fread(input + remaining, 1, sizeof input - remaining, stdin);
            check(!ferror(stdin), "stdin read failed");
            if (!size) break;
            remaining += size;
            const Byte* p = input;
            while (remaining >= 2) {
                uint16_t n = be16(p);
                check(n >= 12 && n <= 50, "invalid ITCH length prefix");
                if (remaining < n + 2u) break;
                message(p + 2, n);
                p += n + 2;
                remaining -= n + 2;
            }
            memmove(input, p, remaining);
        }
        check(prefix || !remaining, "truncated ITCH record");
        if (remaining) fprintf(stderr, "partial tail discarded: %zu bytes\n", remaining);
        check(found == requested.size(), "requested symbol absent from stock directory");
        check(fflush(stdout) == 0, "stdout flush failed");
        report(prefix ? "prefix" : "complete");
    }
};
} // namespace

int main(int argc, char** argv) {
    static Extractor ex;
    try {
#ifdef _WIN32
        check(_setmode(_fileno(stdin), _O_BINARY) != -1 &&
              _setmode(_fileno(stdout), _O_BINARY) != -1, "binary mode failed");
#endif
        const bool prefix = argc > 1 && strcmp(argv[1], "--prefix") == 0;
        const int first = prefix ? 2 : 1;
        check(argc > first, "usage: itch_extract [--prefix] SOXX SOXL < daily.itch > symbols.bin");
        for (int i = first; i < argc; ++i) {
            size_t n = strlen(argv[i]);
            check(n && n <= 8, "expected a 1-8 byte Nasdaq symbol");
            uint64_t key = 0x2020202020202020ULL;
            memcpy(&key, argv[i], n);
            ex.requested.insert(key);
        }
        ex.run(prefix);
        return 0;
    } catch (const exception& e) {
        ex.report("failed");
        fprintf(stderr, "ERROR: %s\n", e.what());
        return 1;
    }
}
