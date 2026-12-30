#include "crypto.h"

#include <bcrypt.h>

#include <algorithm>
#include <cstring>

void RandomBytes(void* p, size_t n) {
    if (BCryptGenRandom(nullptr, (PUCHAR)p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) throw Error("No random numbers");
}

static Bytes Hash(BCRYPT_ALG_HANDLE alg, const void* p, size_t n, size_t size) {
    Bytes out(size);
    if (BCryptHash(alg, nullptr, 0, (PUCHAR)p, (ULONG)n, out.data(), (ULONG)size) != 0) throw Error("Hashing failed");
    return out;
}
Bytes Sha1(const std::string& s) { return Hash(BCRYPT_SHA1_ALG_HANDLE, s.data(), s.size(), 20); }
Bytes Sha256(const Bytes& b) { return Hash(BCRYPT_SHA256_ALG_HANDLE, b.data(), b.size(), 32); }

std::string Rc4Drop1024(const Bytes& key, const std::string& data) {
    if (key.empty()) throw Error("Empty key");
    uint8_t s[256], i = 0, j = 0;
    for (int k = 0; k < 256; ++k) s[k] = (uint8_t)k;
    for (int k = 0; k < 256; ++k) {
        j = (uint8_t)(j + s[k] + key[k % key.size()]);
        std::swap(s[k], s[j]);
    }
    j = 0;
    auto next = [&] {
        j = (uint8_t)(j + s[++i]);
        std::swap(s[i], s[j]);
        return s[(uint8_t)(s[i] + s[j])];
    };
    for (int k = 0; k < 1024; ++k) next();
    std::string out = data;
    for (char& c : out) c = (char)(c ^ next());
    return out;
}

// ---------- Curve25519, after TweetNaCl (public domain) ----------

using Gf = int64_t[16];

static void Carry(Gf o) {
    for (int i = 0; i < 16; ++i) {
        o[i] += 1LL << 16;
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * 65536;
    }
}
static void Swap(Gf p, Gf q, int b) {
    int64_t c = ~(int64_t)(b - 1);
    for (int i = 0; i < 16; ++i) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}
static void Pack(uint8_t* o, const Gf n) {
    Gf m, t;
    memcpy(t, n, sizeof t);
    Carry(t); Carry(t); Carry(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        Swap(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) {
        o[2 * i] = (uint8_t)t[i];
        o[2 * i + 1] = (uint8_t)(t[i] >> 8);
    }
}
static void Add(Gf o, const Gf a, const Gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i]; }
static void Sub(Gf o, const Gf a, const Gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i]; }
static void Mul(Gf o, const Gf a, const Gf b) {
    int64_t t[31] = {};
    for (int i = 0; i < 16; ++i) for (int j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
    memcpy(o, t, sizeof(Gf));
    Carry(o); Carry(o);
}

Key X25519(const Key& scalar, const Key& point) {
    static const Gf k121665 = {0xDB41, 1};
    Key z = scalar;
    z[31] = (z[31] & 127) | 64;
    z[0] &= 248;
    Gf x, a = {1}, b, c = {}, d = {1}, e, f;
    for (int i = 0; i < 16; ++i) x[i] = point[2 * i] + ((int64_t)point[2 * i + 1] << 8);
    x[15] &= 0x7fff;
    memcpy(b, x, sizeof b);
    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        Swap(a, b, r); Swap(c, d, r);
        Add(e, a, c); Sub(a, a, c);
        Add(c, b, d); Sub(b, b, d);
        Mul(d, e, e); Mul(f, a, a);
        Mul(a, c, a); Mul(c, b, e);
        Add(e, a, c); Sub(a, a, c);
        Mul(b, a, a); Sub(c, d, f);
        Mul(a, c, k121665); Add(a, a, d);
        Mul(c, c, a); Mul(a, d, f);
        Mul(d, b, x); Mul(b, e, e);
        Swap(a, b, r); Swap(c, d, r);
    }
    Gf inv;
    memcpy(inv, c, sizeof inv);
    for (int i = 253; i >= 0; --i) {
        Mul(inv, inv, inv);
        if (i != 2 && i != 4) Mul(inv, inv, c);
    }
    Mul(a, a, inv);
    Key q;
    Pack(q.data(), a);
    return q;
}

Key X25519Public(const Key& secret) { return X25519(secret, Key{9}); }

// ---------- Salsa20 / ChaCha20 ----------

static uint32_t Load(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void Store(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> 8 * i); }
static uint32_t Rol(uint32_t v, int n) { return v << n | v >> (32 - n); }
static const uint32_t kSigma[4] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};

Key HSalsa20(const Key& key) {
    uint32_t x[16] = {};
    for (int i = 0; i < 4; ++i) {
        x[5 * i] = kSigma[i];
        x[1 + i] = Load(&key[4 * i]);
        x[11 + i] = Load(&key[16 + 4 * i]);
    }
    auto quarter = [&](int a, int b, int c, int d) {
        x[b] ^= Rol(x[a] + x[d], 7);
        x[c] ^= Rol(x[b] + x[a], 9);
        x[d] ^= Rol(x[c] + x[b], 13);
        x[a] ^= Rol(x[d] + x[c], 18);
    };
    for (int i = 0; i < 10; ++i) {
        quarter(0, 4, 8, 12); quarter(5, 9, 13, 1); quarter(10, 14, 2, 6); quarter(15, 3, 7, 11);
        quarter(0, 1, 2, 3); quarter(5, 6, 7, 4); quarter(10, 11, 8, 9); quarter(15, 12, 13, 14);
    }
    Key out;
    static const int pick[8] = {0, 5, 10, 15, 6, 7, 8, 9};
    for (int i = 0; i < 8; ++i) Store(&out[4 * i], x[pick[i]]);
    return out;
}

void ChaCha20(const Key& key, const uint8_t nonce[12], uint8_t* data, size_t n) {
    uint32_t s[16];
    memcpy(s, kSigma, sizeof kSigma);
    for (int i = 0; i < 8; ++i) s[4 + i] = Load(&key[4 * i]);
    s[12] = 0;
    for (int i = 0; i < 3; ++i) s[13 + i] = Load(nonce + 4 * i);
    for (size_t pos = 0; pos < n; pos += 64, ++s[12]) {
        uint32_t x[16];
        memcpy(x, s, sizeof x);
        auto quarter = [&](int a, int b, int c, int d) {
            x[a] += x[b]; x[d] = Rol(x[d] ^ x[a], 16);
            x[c] += x[d]; x[b] = Rol(x[b] ^ x[c], 12);
            x[a] += x[b]; x[d] = Rol(x[d] ^ x[a], 8);
            x[c] += x[d]; x[b] = Rol(x[b] ^ x[c], 7);
        };
        for (int i = 0; i < 10; ++i) {
            quarter(0, 4, 8, 12); quarter(1, 5, 9, 13); quarter(2, 6, 10, 14); quarter(3, 7, 11, 15);
            quarter(0, 5, 10, 15); quarter(1, 6, 11, 12); quarter(2, 7, 8, 13); quarter(3, 4, 9, 14);
        }
        uint8_t block[64];
        for (int i = 0; i < 16; ++i) Store(block + 4 * i, x[i] + s[i]);
        for (size_t i = 0; i < std::min<size_t>(64, n - pos); ++i) data[pos + i] ^= block[i];
    }
}

KeyPair NewKeyPair() {
    KeyPair k;
    RandomBytes(k.secret.data(), k.secret.size());
    k.pub = X25519Public(k.secret);
    return k;
}

Key SharedKey(const Key& peerPublic, const Key& secret) { return HSalsa20(X25519(secret, peerPublic)); }

Bytes Seal(const Key& key, const uint8_t* p, size_t n) {
    Bytes out(8 + n);
    RandomBytes(out.data(), 8);
    if (n) memcpy(out.data() + 8, p, n);
    uint8_t nonce[12] = {};
    memcpy(nonce + 4, out.data(), 8);
    ChaCha20(key, nonce, out.data() + 8, n);
    return out;
}

Bytes Open(const Key& key, const uint8_t* p, size_t n) {
    if (n < 8) throw Error("Encrypted data too short");
    uint8_t nonce[12] = {};
    memcpy(nonce + 4, p, 8);
    Bytes out(p + 8, p + n);
    ChaCha20(key, nonce, out.data(), out.size());
    return out;
}
