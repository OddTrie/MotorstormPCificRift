/* SCE-RT (the PS3 Medius transport): framing, the session cipher and hash,
 * and the textbook 512-bit RSA the handshake uses. The cipher step and the
 * word loop are the game's own (EBOOT func_006967A8 / func_006968FC /
 * func_00696A78, constants 0x5B3AA654 and 0x75970A4D), written out in C++;
 * the RSA is plain modular exponentiation. */
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace rt {

enum : uint8_t { CTX_RC_SERVER = 1, CTX_RC_CLIENT = 3, CTX_RSA = 7 };

using bytes = std::vector<uint8_t>;

inline uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t ld32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
inline void st32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

struct State { uint32_t s[4]; };

inline void step(State& st)
{
    uint32_t r16 = st.s[0], r17 = st.s[1], r18 = st.s[2], r19 = st.s[3];
    r19 ^= 0x5B3AA654u;
    r18 = rol(r18 + r16 + r19, 7);
    r17 = r17 + r19 + r18;
    r18 ^= 0x75970A4Du;
    r17 = rol(r17, 11);
    r16 = r16 + r18 + r17;
    r16 = (r16 >> 15) | (r16 << 17);
    uint32_t r0 = r16 & r17;
    r17 = ~r17;
    r0 |= r18 & r17;
    r19 = r19 + r0;
    r16 = ~r16;
    st.s[0] = r16; st.s[1] = r17; st.s[2] = r18; st.s[3] = r19;
}

/* One pass over data in 32-bit little-endian words (zero-padded). out, when
 * given, gets len bytes: the cipher text, or with decrypt the plain text. */
inline void pass(const uint8_t* data, size_t len, State& st, uint8_t* out, bool decrypt)
{
    for (size_t i = 0; i < len; i += 4) {
        uint8_t w4[4] = {0, 0, 0, 0};
        memcpy(w4, data + i, len - i < 4 ? len - i : 4);
        uint32_t w = ld32(w4);
        step(st);
        if (decrypt) w ^= st.s[3];
        st.s[3] ^= w;
        if (out) {
            uint8_t o[4]; st32(o, decrypt ? w : st.s[3]);
            memcpy(out + i, o, len - i < 4 ? len - i : 4);
        }
    }
}

inline State hash_iv()
{
    State s{{0, 0, 0, 0}};
    uint8_t z[16] = {0};
    pass(z, 16, s, nullptr, false);
    return s;
}

inline uint32_t hash(const uint8_t* data, size_t len, uint8_t ctx)
{
    static const State iv = hash_iv();
    State s = iv;
    for (size_t i = 0; i < len; i += 4) {
        uint8_t w4[4] = {0, 0, 0, 0};
        memcpy(w4, data + i, len - i < 4 ? len - i : 4);
        step(s);
        s.s[3] ^= ld32(w4);
    }
    return ((s.s[0] + s.s[1] + s.s[2] + s.s[3]) & 0x1FFFFFFFu) | (uint32_t)ctx << 29;
}

/* The 4 hash bytes as sent: little-endian. Empty: no encryption. */
inline bool hash_empty(const uint8_t h[4]) { return !h[0] && !h[1] && !h[2] && !(h[3] & 0x1F); }

struct RCQ {
    uint8_t key[64] = {0};
    uint8_t ctx = CTX_RC_CLIENT;
    bool set = false;

    State seed(const uint8_t h[4]) const
    {
        State s{{ld32(key), ld32(key + 4), ld32(key + 8), ld32(key + 12)}};
        pass(h, 4, s, nullptr, false);
        uint8_t ivb[16];
        for (int i = 0; i < 4; i++) st32(ivb + 4 * i, s.s[i]);
        uint8_t tmp[16];
        pass(ivb, 16, s, tmp, false);
        return s;
    }
    /* c gets len bytes; h the hash. */
    void encrypt(const uint8_t* p, size_t len, uint8_t* c, uint8_t h[4]) const
    {
        st32(h, hash(p, len, ctx));
        State s = seed(h);
        pass(p, len, s, c, false);
    }
    bool decrypt(const uint8_t* c, size_t len, const uint8_t h[4], uint8_t* p) const
    {
        if (hash_empty(h)) { memmove(p, c, len); return true; }
        State s = seed(h);
        pass(c, len, s, p, true);
        return hash(p, len, (uint8_t)(h[3] >> 5)) == ld32(h);
    }
};

/* ---- 512-bit RSA (numbers little-endian, 32-bit limbs) ---- */

struct Big {
    static const int N = 34;   /* 1088 bits: room for a 1024-bit product */
    uint32_t w[N] = {0};

    static Big from_le(const uint8_t* b, size_t n)
    {
        Big r;
        for (size_t i = 0; i < n && i < 4 * (size_t)N; i++) r.w[i / 4] |= (uint32_t)b[i] << (8 * (i % 4));
        return r;
    }
    void to_le(uint8_t* b, size_t n) const
    {
        for (size_t i = 0; i < n; i++) b[i] = i < 4 * (size_t)N ? (uint8_t)(w[i / 4] >> (8 * (i % 4))) : 0;
    }
    int bits() const
    {
        for (int i = N - 1; i >= 0; i--)
            if (w[i]) { int b = 32; while (!(w[i] >> (b - 1))) b--; return 32 * i + b; }
        return 0;
    }
    bool bit(int i) const { return (w[i / 32] >> (i % 32)) & 1; }
    int cmp(const Big& o) const
    {
        for (int i = N - 1; i >= 0; i--) if (w[i] != o.w[i]) return w[i] < o.w[i] ? -1 : 1;
        return 0;
    }
    void sub(const Big& o)
    {
        uint64_t borrow = 0;
        for (int i = 0; i < N; i++) {
            uint64_t d = (uint64_t)w[i] - o.w[i] - borrow;
            w[i] = (uint32_t)d; borrow = (d >> 63) & 1;
        }
    }
    void add(const Big& o)
    {
        uint64_t c = 0;
        for (int i = 0; i < N; i++) { c += (uint64_t)w[i] + o.w[i]; w[i] = (uint32_t)c; c >>= 32; }
    }
    void shl1()
    {
        for (int i = N - 1; i > 0; i--) w[i] = w[i] << 1 | w[i - 1] >> 31;
        w[0] <<= 1;
    }
};

/* a mod m by shift and subtract. */
inline Big mod(const Big& a, const Big& m)
{
    Big r;
    for (int i = a.bits() - 1; i >= 0; i--) {
        r.shl1();
        r.w[0] |= a.bit(i);
        if (r.cmp(m) >= 0) r.sub(m);
    }
    return r;
}

inline Big mulmod(const Big& a, const Big& b, const Big& m)
{
    Big p;
    const int n = Big::N / 2;   /* operands are below m: at most 17 limbs */
    for (int i = 0; i < n; i++) {
        uint64_t c = 0;
        for (int j = 0; j < n && i + j < Big::N; j++) {
            c += (uint64_t)a.w[i] * b.w[j] + p.w[i + j];
            p.w[i + j] = (uint32_t)c; c >>= 32;
        }
        if (i + n < Big::N) p.w[i + n] = (uint32_t)c;
    }
    return mod(p, m);
}

inline Big powmod(Big b, const Big& e, const Big& m)
{
    Big r; r.w[0] = 1;
    b = mod(b, m);
    for (int i = e.bits() - 1; i >= 0; i--) {
        r = mulmod(r, r, m);
        if (e.bit(i)) r = mulmod(r, b, m);
    }
    return r;
}

struct RSA {
    Big n, e, d;
    bool has_d = false;

    /* 64 bytes of cipher text (the plain text is at most 64 bytes). */
    void encrypt(const uint8_t* p, size_t len, uint8_t* c, uint8_t h[4]) const
    {
        st32(h, hash(p, len, CTX_RSA));
        Big m = Big::from_le(p, len);
        powmod(m, e, n).to_le(c, len > 64 ? len : 64);
    }
    bool decrypt(const uint8_t* c, size_t len, const uint8_t h[4], uint8_t* p) const
    {
        if (hash_empty(h)) { memmove(p, c, len); return true; }
        Big m = powmod(Big::from_le(c, len), d, n);
        for (int k = 0; k < 2; k++) {
            m.to_le(p, len);
            if (hash(p, len, (uint8_t)(h[3] >> 5)) == ld32(h)) return true;
            m.add(n);
        }
        powmod(Big::from_le(c, len), d, n).to_le(p, len);
        return false;
    }
};

/* Big-endian decimal or hex string -> Big. */
inline Big big_from_dec(const char* s)
{
    Big r;
    for (; *s; s++) {
        uint64_t c = (uint64_t)(*s - '0');
        for (int i = 0; i < Big::N; i++) { c += (uint64_t)r.w[i] * 10; r.w[i] = (uint32_t)c; c >>= 32; }
    }
    return r;
}

/* ---- framing: id (bit 7 = encrypted), u16 length, [4-byte hash], body ---- */

inline bytes frame(uint8_t id, const uint8_t* p, size_t len, const RCQ* rc = nullptr, const RSA* rsa = nullptr)
{
    bytes out;
    if ((rc || rsa) && len) {
        size_t clen = rsa ? (len > 64 ? len : 64) : len;
        out.resize(7 + clen);
        out[0] = (uint8_t)(id | 0x80);
        out[1] = (uint8_t)len; out[2] = (uint8_t)(len >> 8);
        if (rsa) rsa->encrypt(p, len, &out[7], &out[3]);
        else rc->encrypt(p, len, &out[7], &out[3]);
        if (rsa) { out[1] = (uint8_t)clen; out[2] = (uint8_t)(clen >> 8); }   /* only 64-byte keys go this way */
    } else {
        out.resize(3 + len);
        out[0] = id; out[1] = (uint8_t)len; out[2] = (uint8_t)(len >> 8);
        if (len) memcpy(&out[3], p, len);
    }
    return out;
}

struct Msg { uint8_t id; bool enc; uint8_t h[4]; bytes body; };

/* Whole messages off the front of buf; the rest stays. */
inline std::vector<Msg> parse(bytes& buf)
{
    std::vector<Msg> out;
    size_t i = 0;
    while (buf.size() - i >= 3) {
        uint8_t id = buf[i];
        size_t len = buf[i + 1] | buf[i + 2] << 8;
        size_t hl = (id >= 0x80 && len) ? 4 : 0;
        if (buf.size() - i < 3 + hl + len) break;
        Msg m;
        m.id = id & 0x7F;
        m.enc = hl != 0;
        memset(m.h, 0, 4);
        if (hl) memcpy(m.h, &buf[i + 3], 4);
        m.body.assign(buf.begin() + (long)(i + 3 + hl), buf.begin() + (long)(i + 3 + hl + len));
        out.push_back(std::move(m));
        i += 3 + hl + len;
    }
    buf.erase(buf.begin(), buf.begin() + (long)i);
    return out;
}

} /* namespace rt */
