// Hash implementations used by the executor bridge (crypt.hash). String in,
// hex out, no dependency beyond the generated constant tables.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "unc_hash_tables.h"

namespace unc {

inline std::string to_hex(const uint8_t* d, size_t n) {
    static const char* kHex = "0123456789abcdef";
    std::string s(n * 2, '0');
    for (size_t i = 0; i < n; i++) {
        s[i * 2] = kHex[d[i] >> 4];
        s[i * 2 + 1] = kHex[d[i] & 15];
    }
    return s;
}

inline uint32_t rotl32(uint32_t x, int c) { return c ? (x << c) | (x >> (32 - c)) : x; }
inline uint32_t rotr32(uint32_t x, int c) { return c ? (x >> c) | (x << (32 - c)) : x; }
inline uint64_t rotl64(uint64_t x, int c) { return c ? (x << c) | (x >> (64 - c)) : x; }
inline uint64_t rotr64(uint64_t x, int c) { return c ? (x >> c) | (x << (64 - c)) : x; }

inline uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
inline uint64_t be64(const uint8_t* p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}
inline uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t le64(const uint8_t* p) {
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}
inline void put_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
inline void put_be64(uint8_t* p, uint64_t v) {
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)v);
}
inline void put_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// ---------------------------------------------------------------------- MD5
inline std::string md5(const std::string& in) {
    static const int S[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
    };
    uint32_t h0 = 0x67452301u, h1 = 0xefcdab89u, h2 = 0x98badcfeu, h3 = 0x10325476u;
    std::vector<uint8_t> m(in.begin(), in.end());
    uint64_t bits = (uint64_t)in.size() * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 0; i < 8; i++) m.push_back((uint8_t)(bits >> (8 * i)));

    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t M[16];
        for (int i = 0; i < 16; i++) M[i] = le32(&m[off + i * 4]);
        uint32_t a = h0, b = h1, c = h2, d = h3;
        for (int i = 0; i < 64; i++) {
            uint32_t f, g;
            if (i < 16) { f = (b & c) | (~b & d); g = (uint32_t)i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (uint32_t)((5 * i + 1) % 16); }
            else if (i < 48) { f = b ^ c ^ d; g = (uint32_t)((3 * i + 5) % 16); }
            else { f = c ^ (b | ~d); g = (uint32_t)((7 * i) % 16); }
            uint32_t tmp = d;
            d = c;
            c = b;
            b = b + rotl32(f + a + unc_tables::KMD5[i] + M[g], S[i]);
            a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d;
    }
    uint8_t out[16];
    put_le32(out, h0);
    put_le32(out + 4, h1);
    put_le32(out + 8, h2);
    put_le32(out + 12, h3);
    return to_hex(out, sizeof out);
}

// --------------------------------------------------------------------- SHA1
inline std::string sha1(const std::string& in) {
    uint32_t h[5] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u};
    std::vector<uint8_t> m(in.begin(), in.end());
    uint64_t bits = (uint64_t)in.size() * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; i--) m.push_back((uint8_t)(bits >> (8 * i)));

    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) w[i] = be32(&m[off + i * 4]);
        for (int i = 16; i < 80; i++)
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdcu; }
            else { f = b ^ c ^ d; k = 0xca62c1d6u; }
            uint32_t tmp = rotl32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = tmp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    uint8_t out[20];
    for (int i = 0; i < 5; i++) put_be32(out + i * 4, h[i]);
    return to_hex(out, sizeof out);
}

// ------------------------------------------------------------------- SHA256
inline std::string sha256(const std::string& in) {
    uint32_t h[8];
    for (int i = 0; i < 8; i++) h[i] = unc_tables::IV256[i];
    std::vector<uint8_t> m(in.begin(), in.end());
    uint64_t bits = (uint64_t)in.size() * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; i--) m.push_back((uint8_t)(bits >> (8 * i)));

    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = be32(&m[off + i * 4]);
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + unc_tables::K256[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e;
            e = d + t1;
            d = c; c = b; b = a;
            a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    uint8_t out[32];
    for (int i = 0; i < 8; i++) put_be32(out + i * 4, h[i]);
    return to_hex(out, sizeof out);
}

// --------------------------------------------------------------- SHA512/384
inline std::string sha512_core(const std::string& in, const uint64_t iv[8], size_t outbytes) {
    uint64_t h[8];
    for (int i = 0; i < 8; i++) h[i] = iv[i];
    std::vector<uint8_t> m(in.begin(), in.end());
    uint64_t bits = (uint64_t)in.size() * 8;
    m.push_back(0x80);
    while (m.size() % 128 != 112) m.push_back(0);
    for (int i = 0; i < 8; i++) m.push_back(0);  // high half of the 128-bit length
    for (int i = 7; i >= 0; i--) m.push_back((uint8_t)(bits >> (8 * i)));

    for (size_t off = 0; off < m.size(); off += 128) {
        uint64_t w[80];
        for (int i = 0; i < 16; i++) w[i] = be64(&m[off + i * 8]);
        for (int i = 16; i < 80; i++) {
            uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
            uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint64_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint64_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 80; i++) {
            uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
            uint64_t ch = (e & f) ^ (~e & g);
            uint64_t t1 = hh + S1 + ch + unc_tables::K512[i] + w[i];
            uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
            uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint64_t t2 = S0 + maj;
            hh = g; g = f; f = e;
            e = d + t1;
            d = c; c = b; b = a;
            a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    uint8_t out[64];
    for (int i = 0; i < 8; i++) put_be64(out + i * 8, h[i]);
    return to_hex(out, outbytes);
}

inline std::string sha512(const std::string& in) {
    return sha512_core(in, unc_tables::IV512, 64);
}
inline std::string sha384(const std::string& in) {
    return sha512_core(in, unc_tables::IV384, 48);
}

// --------------------------------------------------------------------- SHA3
inline void keccakf(uint64_t s[25]) {
    static const int R[25] = {
        0, 1, 62, 28, 27,
        36, 44, 6, 55, 20,
        3, 10, 43, 25, 39,
        41, 45, 15, 21, 8,
        18, 2, 61, 56, 14,
    };
    for (int round = 0; round < 24; round++) {
        uint64_t C[5], D[5], B[25];
        for (int x = 0; x < 5; x++)
            C[x] = s[x] ^ s[x + 5] ^ s[x + 10] ^ s[x + 15] ^ s[x + 20];
        for (int x = 0; x < 5; x++) D[x] = C[(x + 4) % 5] ^ rotl64(C[(x + 1) % 5], 1);
        for (int i = 0; i < 25; i++) s[i] ^= D[i % 5];
        for (int x = 0; x < 5; x++)
            for (int y = 0; y < 5; y++)
                B[y + 5 * ((2 * x + 3 * y) % 5)] = rotl64(s[x + 5 * y], R[x + 5 * y]);
        for (int x = 0; x < 5; x++)
            for (int y = 0; y < 5; y++)
                s[x + 5 * y] = B[x + 5 * y] ^ ((~B[(x + 1) % 5 + 5 * y]) & B[(x + 2) % 5 + 5 * y]);
        s[0] ^= unc_tables::KECCAK_RC[round];
    }
}

inline std::string sha3(const std::string& in, size_t outlen) {
    const size_t rate = 200 - 2 * outlen;  // bytes
    uint64_t s[25] = {0};
    std::vector<uint8_t> m(in.begin(), in.end());
    m.push_back(0x06);
    while (m.size() % rate != 0) m.push_back(0);
    m.back() |= 0x80;

    for (size_t off = 0; off < m.size(); off += rate) {
        for (size_t i = 0; i < rate / 8; i++) s[i] ^= le64(&m[off + i * 8]);
        keccakf(s);
    }
    std::string out(outlen, '\0');
    size_t got = 0;
    while (got < outlen) {
        for (size_t i = 0; i < rate / 8 && got < outlen; i++) {
            uint64_t v = s[i];
            for (int b = 0; b < 8 && got < outlen; b++) out[got++] = (char)((v >> (8 * b)) & 0xff);
        }
        if (got < outlen) keccakf(s);
    }
    return to_hex((const uint8_t*)out.data(), out.size());
}

inline bool hash_hex(const std::string& algo_in, const std::string& data,
                     std::string& out, std::string& err) {
    std::string a;
    for (char c : algo_in) {
        if (c == '-' || c == '_' || c == ' ') continue;
        a.push_back((char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c));
    }
    if (a == "md5") out = md5(data);
    else if (a == "sha1") out = sha1(data);
    else if (a == "sha256") out = sha256(data);
    else if (a == "sha384") out = sha384(data);
    else if (a == "sha512") out = sha512(data);
    else if (a == "sha3224") out = sha3(data, 28);
    else if (a == "sha3256") out = sha3(data, 32);
    else if (a == "sha3384") out = sha3(data, 48);
    else if (a == "sha3512") out = sha3(data, 64);
    else {
        err = "crypt.hash: unsupported algorithm " + algo_in;
        return false;
    }
    return true;
}

}  // namespace unc
