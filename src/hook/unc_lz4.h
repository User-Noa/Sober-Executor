// LZ4 block-format codec for lz4compress/lz4decompress. Block format only
// (no frame header), which is what executors expose and what the UNC check
// round-trips.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace unc {

inline void lz4_put_len(std::string& out, size_t len) {
    while (len >= 255) {
        out.push_back((char)255);
        len -= 255;
    }
    out.push_back((char)len);
}

// litlen literals followed by an offset/match, or a trailing literals-only run
// when mlen == 0.
inline void lz4_seq(std::string& out, const uint8_t* lit, size_t litlen,
                    size_t offset, size_t mlen) {
    uint8_t token = (uint8_t)((litlen < 15 ? litlen : 15) << 4);
    if (mlen) token |= (uint8_t)((mlen - 4) < 15 ? (mlen - 4) : 15);
    out.push_back((char)token);
    if (litlen >= 15) lz4_put_len(out, litlen - 15);
    if (litlen) out.append((const char*)lit, litlen);
    if (mlen) {
        out.push_back((char)(offset & 0xff));
        out.push_back((char)((offset >> 8) & 0xff));
        if (mlen - 4 >= 15) lz4_put_len(out, mlen - 4 - 15);
    }
}

inline std::string lz4_compress(const std::string& in) {
    const uint8_t* src = (const uint8_t*)in.data();
    size_t n = in.size();
    std::string out;
    out.reserve(n + n / 255 + 16);
    if (n == 0) {
        out.push_back(0);
        return out;
    }

    size_t anchor = 0, i = 0;
    if (n >= 13) {
        const unsigned kHashBits = 12;
        std::vector<int> table(1u << kHashBits, -1);
        while (i + 12 <= n) {
            uint32_t seq;
            memcpy(&seq, src + i, 4);
            unsigned h = (unsigned)((seq * 2654435761u) >> (32 - kHashBits));
            int ref = table[h];
            table[h] = (int)i;
            if (ref >= 0 && i - (size_t)ref <= 65535 &&
                memcmp(src + ref, src + i, 4) == 0) {
                size_t mlen = 4;
                while (i + mlen < n && src[ref + mlen] == src[i + mlen]) mlen++;
                lz4_seq(out, src + anchor, i - anchor, i - (size_t)ref, mlen);
                i += mlen;
                anchor = i;
            } else {
                i++;
            }
        }
    }
    lz4_seq(out, src + anchor, n - anchor, 0, 0);
    return out;
}

inline bool lz4_decompress(const std::string& in, size_t out_size,
                           std::string& out, std::string& err) {
    out.clear();
    if (out_size > (64u << 20)) {
        err = "lz4: output too large";
        return false;
    }
    out.reserve(out_size);
    const uint8_t* p = (const uint8_t*)in.data();
    size_t n = in.size(), i = 0;
    while (i < n) {
        uint8_t token = p[i++];
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (i >= n) { err = "lz4: truncated literals"; return false; }
                b = p[i++];
                lit += b;
            } while (b == 255);
        }
        if (i + lit > n) { err = "lz4: truncated block"; return false; }
        if (out.size() + lit > out_size) { err = "lz4: output overflow"; return false; }
        out.append((const char*)(p + i), lit);
        i += lit;
        if (i == n) break;

        if (i + 2 > n) { err = "lz4: truncated offset"; return false; }
        size_t off = (size_t)p[i] | ((size_t)p[i + 1] << 8);
        i += 2;
        if (off == 0 || off > out.size()) { err = "lz4: bad offset"; return false; }

        size_t mlen = (size_t)(token & 15) + 4;
        if ((token & 15) == 15) {
            uint8_t b;
            do {
                if (i >= n) { err = "lz4: truncated match"; return false; }
                b = p[i++];
                mlen += b;
            } while (b == 255);
        }
        if (out.size() + mlen > out_size) { err = "lz4: output overflow"; return false; }
        for (size_t k = 0; k < mlen; k++) out.push_back(out[out.size() - off]);
    }
    if (out.size() != out_size) { err = "lz4: size mismatch"; return false; }
    return true;
}

}  // namespace unc
