// Feed one decompressed IEX DEEP 1.0 daily PCAPNG on stdin.
// stdout: repeated <uint64 sequence, uint16 length, raw message> (little endian).
// Accept output only after a zero exit code AND a successful upstream gzip check.
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {
using namespace std;
using Byte = unsigned char;
static_assert(endian::native == endian::little);

template<class T> T le(const Byte* p) {
    T n;
    memcpy(&n, p, sizeof n);
    return n;
}
unsigned be16(const Byte* p) { return p[0] * 256u + p[1]; }
void require(bool ok, const char* msg) { if (!ok) throw runtime_error(msg); }

// Avoid two CRT reads per packet. A partial block is retained across refills.
struct Reader {
    static constexpr size_t limit = 1 << 20;
    Byte data[4 * limit];
    size_t pos = 0, end = 0;

    bool ensure(size_t n) {
        if (end - pos >= n) return true;
        end -= pos;
        memmove(data, data + pos, end);
        pos = 0;
        while (end < n) {
            size_t count = fread(data + end, 1, sizeof data - end, stdin);
            require(!ferror(stdin), "stdin read failed");
            if (!count) return false;
            end += count;
        }
        return true;
    }

    const Byte* next(uint32_t& length) {
        if (!ensure(8)) {
            require(pos == end, "truncated block header");
            return nullptr;
        }
        length = le<uint32_t>(data + pos + 4);
        require(length >= 12 && !(length % 4) && length <= limit, "invalid PCAPNG block length");
        require(ensure(length), "truncated PCAPNG block");
        pos += length;
        require(le<uint32_t>(data + pos - 4) == length, "PCAPNG trailer length mismatch");
        return data + pos - length;
    }
};

struct Extractor {
    vector<uint64_t> symbols;
    uint64_t packets = 0, seq = 1, offset = 0, session = 0, selected = 0, sent = 0;
    uint64_t last_message = 0;

    void packet(const Byte* b, uint32_t length) {
        require(length >= 32 && !le<uint32_t>(b + 8), "bad EPB or interface ID");
        auto cap = le<uint32_t>(b + 20);
        require(cap >= 82 && cap <= length - 32 && cap == le<uint32_t>(b + 24),
                "invalid or truncated Ethernet frame");
        const auto ip = b + 28 + 14;
        unsigned ihl = (ip[0] & 15) * 4;
        require(be16(ip - 2) == 0x0800 && ip[0] >> 4 == 4 && ihl >= 20 &&
                ip[9] == 17 && !(be16(ip + 6) & 0x3fff) &&
                cap >= 14 + ihl + 48 && be16(ip + 2) == cap - 14, "invalid IPv4 UDP frame");
        auto udp = ip + ihl;
        auto h = udp + 8;
        require(be16(udp + 4) == cap - 14 - ihl, "UDP length mismatch");
        require(h[0] == 1 && le<uint16_t>(h + 2) == 0x8004, "expected IEX-TP v1 DEEP 1.0");
        if (!packets) session = le<uint64_t>(h + 4);
        require(session == le<uint64_t>(h + 4), "channel/session changed");
        auto size = le<uint16_t>(h + 12), count = le<uint16_t>(h + 14);
        require(size + 48u == be16(udp + 4), "IEX-TP payload length mismatch");
        require(le<uint64_t>(h + 16) == offset, "IEX-TP offset discontinuity");
        require(le<uint64_t>(h + 24) == seq, "IEX-TP sequence discontinuity");
        sent = le<uint64_t>(h + 32);
        auto msg = h + 40;
        const auto end = msg + size;
        for (unsigned i = 0; i < count; ++i, ++seq) {
            require(end - msg >= 2, "missing message length");
            auto n = le<uint16_t>(msg);
            msg += 2;
            require(n >= 10 && n <= end - msg, "invalid DEEP message length");
            require(msg[0] == 'S' ? n == 10 : n >= 18, "bad DEEP header");
            last_message = le<uint64_t>(msg + 2);
            if (n >= 18 && find(symbols.begin(), symbols.end(), le<uint64_t>(msg + 10)) != symbols.end()) {
                require(fwrite(&seq, 8, 1, stdout) == 1 &&
                        fwrite(msg - 2, n + 2, 1, stdout) == 1, "stdout write failed");
                ++selected;
            }
            msg += n;
        }
        require(msg == end, "IEX-TP message count mismatch");
        offset += size;
        ++packets;
    }

    void run() {
        static Reader input;
        bool section = false, ethernet = false;
        uint32_t length;
        while (auto b = input.next(length)) {
            switch (le<uint32_t>(b)) {
            case 0x0a0d0d0a:
                require(length >= 28 && le<uint32_t>(b + 8) == 0x1a2b3c4d &&
                        le<uint16_t>(b + 12) == 1, "expected little-endian PCAPNG v1");
                section = true;
                ethernet = false;
                break;
            case 1:
                require(section && !ethernet && length >= 20 && le<uint16_t>(b + 8) == 1,
                        "expected one Ethernet interface");
                ethernet = true;
                break;
            case 6:
                require(ethernet, "packet before interface");
                packet(b, length);
                break;
            case 4: case 5: break; // Name resolution / interface statistics.
            default: throw runtime_error("unrecognized PCAPNG block");
            }
        }
        require(packets && seq > 1, "no DEEP data");
        require(fflush(stdout) == 0, "stdout flush failed");
        time_t sec = static_cast<time_t>(sent / 1000000000);
        char utc[32]{};
        auto tm = gmtime(&sec);
        require(tm && strftime(utc, sizeof utc, "%Y-%m-%dT%H:%M:%S", tm), "invalid send time");
        fprintf(stderr, "packets=%llu messages=%llu selected=%llu bytes=%llu "
                "last_message_ns=%llu last_send_ns=%llu last_send=%s.%09lluZ\n",
                packets, seq - 1, selected, offset, last_message, sent, utc, sent % 1000000000);
    }
};
} // namespace

int main(int argc, char** argv) {
    Extractor ex;
    try {
#ifdef _WIN32
        require(_setmode(_fileno(stdin), _O_BINARY) != -1 &&
                _setmode(_fileno(stdout), _O_BINARY) != -1, "binary mode failed");
#endif
        require(argc > 1, "usage: iex_extract SOXX SOXL < daily.pcapng > symbols.bin");
        for (int i = 1; i < argc; ++i) {
            size_t n = strlen(argv[i]);
            require(n && n <= 8, "expected a 1-8 byte IEX symbol");
            uint64_t key = 0x2020202020202020ull;
            memcpy(&key, argv[i], n);
            ex.symbols.push_back(key);
        }
        ex.run();
        return 0;
    } catch (const exception& e) {
        fprintf(stderr, "ERROR after %llu packets, next seq=%llu packet offset=%llu: %s\n",
                ex.packets, ex.seq, ex.offset, e.what());
        return 1;
    }
}
