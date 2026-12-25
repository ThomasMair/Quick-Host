#include "util.h"

#include <errno.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>

#include <cstdlib>

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace qh {

namespace {

struct Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buf[64];
    size_t used = 0;
    uint64_t total = 0;

    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

    void block(const uint8_t* p) {
        static constexpr uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
            0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
            0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
            0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
            0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
            0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
            0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
            0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
            0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = uint32_t(p[i * 4]) << 24 | uint32_t(p[i * 4 + 1]) << 16 |
                   uint32_t(p[i * 4 + 2]) << 8 | p[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t v[8];
        memcpy(v, h, sizeof v);
        for (int i = 0; i < 64; i++) {
            uint32_t s1 = rotr(v[4], 6) ^ rotr(v[4], 11) ^ rotr(v[4], 25);
            uint32_t ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
            uint32_t t1 = v[7] + s1 + ch + k[i] + w[i];
            uint32_t s0 = rotr(v[0], 2) ^ rotr(v[0], 13) ^ rotr(v[0], 22);
            uint32_t maj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
            uint32_t t2 = s0 + maj;
            v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1;
            v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++) h[i] += v[i];
    }

    void update(std::string_view d) {
        total += d.size();
        for (char c : d) {
            buf[used++] = uint8_t(c);
            if (used == 64) { block(buf); used = 0; }
        }
    }

    Digest finish() {
        uint64_t bits = total * 8;
        buf[used++] = 0x80;
        if (used > 56) {
            memset(buf + used, 0, 64 - used);
            block(buf);
            used = 0;
        }
        memset(buf + used, 0, 56 - used);
        for (int i = 0; i < 8; i++) buf[56 + i] = uint8_t(bits >> (56 - 8 * i));
        block(buf);
        Digest out;
        for (int i = 0; i < 8; i++)
            for (int j = 0; j < 4; j++) out[i * 4 + j] = uint8_t(h[i] >> (24 - 8 * j));
        return out;
    }
};

std::string_view view(const Digest& d) {
    return {reinterpret_cast<const char*>(d.data()), d.size()};
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Laenge des gueltigen UTF-8-Zeichens am Anfang von `s`, sonst 0.
size_t utf8Char(std::string_view s) {
    auto b = [&](size_t i) { return uint8_t(s[i]); };
    uint8_t c = b(0);
    if (c < 0x80) return 1;
    size_t n = c >= 0xC2 && c <= 0xDF ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    if (!n || s.size() < n) return 0;
    for (size_t i = 1; i < n; i++)
        if ((b(i) & 0xC0) != 0x80) return 0;
    if (c == 0xE0 && b(1) < 0xA0) return 0;
    if (c == 0xED && b(1) > 0x9F) return 0;
    if (c == 0xF0 && b(1) < 0x90) return 0;
    if (c == 0xF4 && b(1) > 0x8F) return 0;
    return n;
}

}  // namespace

Digest sha256(std::string_view data) {
    Sha256 s;
    s.update(data);
    return s.finish();
}

Digest hmacSha256(std::string_view key, std::string_view data) {
    std::array<char, 64> pad{};
    if (key.size() > 64) {
        Digest d = sha256(key);
        memcpy(pad.data(), d.data(), d.size());
    } else {
        memcpy(pad.data(), key.data(), key.size());
    }
    for (char& c : pad) c ^= 0x36;
    Sha256 inner;
    inner.update({pad.data(), pad.size()});
    inner.update(data);
    Digest in = inner.finish();
    for (char& c : pad) c ^= 0x36 ^ 0x5c;
    Sha256 outer;
    outer.update({pad.data(), pad.size()});
    outer.update(view(in));
    return outer.finish();
}

Digest pbkdf2(std::string_view password, std::string_view salt, int rounds) {
    std::string first(salt);
    first.append("\0\0\0\1", 4);
    Digest u = hmacSha256(password, first);
    Digest out = u;
    for (int i = 1; i < rounds; i++) {
        u = hmacSha256(password, view(u));
        for (size_t j = 0; j < out.size(); j++) out[j] ^= u[j];
    }
    return out;
}

bool equalConstantTime(std::string_view a, std::string_view b) {
    Digest x = sha256(a), y = sha256(b);
    uint8_t diff = 0;
    for (size_t i = 0; i < x.size(); i++) diff |= x[i] ^ y[i];
    return diff == 0;
}

std::string hex(const uint8_t* data, size_t len) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 15];
    }
    return out;
}

std::string randomHex(size_t bytes) {
    std::vector<uint8_t> b(bytes);
    size_t done = 0;
    while (done < bytes) {
        ssize_t n = getrandom(b.data() + done, bytes - done, 0);
        if (n > 0) done += size_t(n);
        else if (errno != EINTR) abort();  // Ohne Zufall keine sichere Anmeldung.
    }
    return hex(b.data(), bytes);
}

std::string jsonString(std::string_view s) {
    std::string out = "\"";
    while (!s.empty()) {
        size_t n = utf8Char(s);
        if (n == 0) {
            out += "\xEF\xBF\xBD";
            s.remove_prefix(1);
            continue;
        }
        if (n == 1) {
            char c = s[0];
            if (c == '"' || c == '\\') { out += '\\'; out += c; }
            else if (uint8_t(c) < 0x20) {
                uint8_t u = uint8_t(c);
                out += "\\u00" + hex(&u, 1);
            } else out += c;
        } else {
            out.append(s.substr(0, n));
        }
        s.remove_prefix(n);
    }
    return out += '"';
}

bool validUtf8(std::string_view s) {
    while (!s.empty()) {
        size_t n = utf8Char(s);
        if (!n) return false;
        s.remove_prefix(n);
    }
    return true;
}

std::string utf16leToUtf8(const uint8_t* d, size_t units) {
    std::string out;
    for (size_t i = 0; i < units; i++) {
        uint32_t c = uint32_t(d[i * 2]) | uint32_t(d[i * 2 + 1]) << 8;
        if (c == 0) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units) {
            uint32_t lo = uint32_t(d[i * 2 + 2]) | uint32_t(d[i * 2 + 3]) << 8;
            if (lo >= 0xDC00 && lo < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            }
        }
        if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xC0 | c >> 6); out += char(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            out += char(0xE0 | c >> 12); out += char(0x80 | (c >> 6 & 63)); out += char(0x80 | (c & 63));
        } else {
            out += char(0xF0 | c >> 18); out += char(0x80 | (c >> 12 & 63));
            out += char(0x80 | (c >> 6 & 63)); out += char(0x80 | (c & 63));
        }
    }
    return out;
}

size_t utf16Length(std::string_view s) {
    size_t n = 0;
    for (char ch : s) {
        uint8_t c = uint8_t(ch);
        if ((c & 0xC0) != 0x80) n += c >= 0xF0 ? 2 : 1;
    }
    return n;
}

std::string urlDecode(std::string_view s, bool plusIsSpace) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && hexValue(s[i + 1]) >= 0 && hexValue(s[i + 2]) >= 0) {
            out += char(hexValue(s[i + 1]) << 4 | hexValue(s[i + 2]));
            i += 2;
        } else if (s[i] == '+' && plusIsSpace) {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string urlEncode(std::string_view s) {
    std::string out;
    for (char ch : s) {
        uint8_t c = uint8_t(ch);
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     c == '-' || c == '_' || c == '.' || c == '~';
        if (plain) out += ch;
        else {
            static const char* digits = "0123456789ABCDEF";
            out += '%';
            out += digits[c >> 4];
            out += digits[c & 15];
        }
    }
    return out;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return out;
}

std::string trim(std::string_view s) {
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\0'; };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return std::string(s);
}

std::vector<std::string> split(std::string_view s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); i++) {
        if (i == s.size() || s[i] == sep) {
            out.emplace_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    return out;
}

bool parseU64(std::string_view s, uint64_t& out) {
    if (s.empty() || s.size() > 19) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + uint64_t(c - '0');
    }
    out = v;
    return true;
}

int64_t nowMs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

uint32_t crc32(uint32_t crc, const uint8_t* p, size_t len) {
    crc = ~crc;
#if defined(__ARM_FEATURE_CRC32)
    while (len >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        crc = __crc32d(crc, v);
        p += 8;
        len -= 8;
    }
    while (len--) crc = __crc32b(crc, *p++);
#else
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    while (len--) crc = table[(crc ^ *p++) & 255] ^ (crc >> 8);
#endif
    return ~crc;
}

}  // namespace qh
