#include "sha256.h"
#include <string.h>
#include <stdio.h>
#if defined(__x86_64__) || defined(__i386__)
#  include <immintrin.h>
#  include <cpuid.h>
#  define HAVE_X86 1
#endif
#if defined(__aarch64__) && defined(__linux__)
#  include <arm_neon.h>
#  include <sys/auxv.h>
#  define HAVE_ARM 1
#  ifndef HWCAP_SHA2
#    define HWCAP_SHA2 (1 << 6)
#  endif
#endif

static const uint32_t K[64] = {
 0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
 0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
 0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
 0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
 0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
 0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
 0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
 0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
static const uint32_t IV[8] = {
 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

/* ---------------- scalar ---------------- */
static void tf_scalar(uint32_t st[8], const uint32_t win[16]) {
    uint32_t w[16]; memcpy(w, win, 64);
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t wi;
        if (i < 16) wi = w[i];
        else {
            uint32_t x = w[(i + 1) & 15], y = w[(i + 14) & 15];
            uint32_t s0 = ROR(x, 7) ^ ROR(x, 18) ^ (x >> 3);
            uint32_t s1 = ROR(y, 17) ^ ROR(y, 19) ^ (y >> 10);
            wi = w[i & 15] = w[i & 15] + s0 + w[(i + 9) & 15] + s1;
        }
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t t1 = h + S1 + ((e & f) ^ (~e & g)) + K[i] + wi;
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t t2 = S0 + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static inline uint32_t bswap32(uint32_t x) { return __builtin_bswap32(x); }
typedef void (*tf_fn)(uint32_t st[8], const uint32_t w[16]);

static inline int state_meets_target(const uint32_t st[8], const uint32_t t[8]) {
    for (int i = 7; i >= 0; i--) {
        uint32_t h = bswap32(st[i]);
        if (h > t[i]) return 0;
        if (h < t[i]) return 1;
    }
    return 1;
}
static inline void hash_state(tf_fn tf, const work_t *wk, uint32_t nonce, uint32_t out[8]) {
    uint32_t w[16] = { wk->tail[0], wk->tail[1], wk->tail[2], bswap32(nonce), 0x80000000u,
                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 640 };
    uint32_t s[8]; memcpy(s, wk->mid, 32);
    tf(s, w);
    uint32_t w2[16] = { s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], 0x80000000u,
                        0, 0, 0, 0, 0, 0, 256 };
    memcpy(out, IV, 32);
    tf(out, w2);
}

static int scan_generic(tf_fn tf, const work_t *wk, uint32_t start, uint32_t count,
                        uint32_t *nonce_out, uint64_t *done) {
    uint32_t t7 = wk->target[7];
    for (uint32_t i = 0; i < count; i++) {
        uint32_t n = start + i, st[8];
        hash_state(tf, wk, n, st);
        if (bswap32(st[7]) <= t7 && state_meets_target(st, wk->target)) {
            *nonce_out = n; *done = (uint64_t)i + 1; return 1;
        }
    }
    *done = count; return 0;
}

/* ---------------- x86: AVX2, 8 nonces per pass ---------------- */
#ifdef HAVE_X86
#define TGT_AVX2 __attribute__((target("avx2")))
#define V8 __m256i
#define VROR(x, n) _mm256_or_si256(_mm256_srli_epi32((x), (n)), _mm256_slli_epi32((x), 32 - (n)))
#define VX3(a, b, c) _mm256_xor_si256(_mm256_xor_si256((a), (b)), (c))

TGT_AVX2 static void tf8(V8 st[8], V8 w[16]) {
    V8 a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
#pragma GCC unroll 64
    for (int i = 0; i < 64; i++) {
        V8 wi;
        if (i < 16) wi = w[i];
        else {
            V8 x = w[(i + 1) & 15], y = w[(i + 14) & 15];
            V8 s0 = VX3(VROR(x, 7), VROR(x, 18), _mm256_srli_epi32(x, 3));
            V8 s1 = VX3(VROR(y, 17), VROR(y, 19), _mm256_srli_epi32(y, 10));
            wi = w[i & 15] = _mm256_add_epi32(_mm256_add_epi32(w[i & 15], s0), _mm256_add_epi32(w[(i + 9) & 15], s1));
        }
        V8 S1 = VX3(VROR(e, 6), VROR(e, 11), VROR(e, 25));
        V8 ch = _mm256_xor_si256(_mm256_and_si256(e, f), _mm256_andnot_si256(e, g));
        V8 t1 = _mm256_add_epi32(_mm256_add_epi32(h, S1), _mm256_add_epi32(_mm256_add_epi32(ch, _mm256_set1_epi32((int)K[i])), wi));
        V8 S0 = VX3(VROR(a, 2), VROR(a, 13), VROR(a, 22));
        V8 mj = VX3(_mm256_and_si256(a, b), _mm256_and_si256(a, c), _mm256_and_si256(b, c));
        V8 t2 = _mm256_add_epi32(S0, mj);
        h = g; g = f; f = e; e = _mm256_add_epi32(d, t1); d = c; c = b; b = a; a = _mm256_add_epi32(t1, t2);
    }
    st[0] = _mm256_add_epi32(st[0], a); st[1] = _mm256_add_epi32(st[1], b);
    st[2] = _mm256_add_epi32(st[2], c); st[3] = _mm256_add_epi32(st[3], d);
    st[4] = _mm256_add_epi32(st[4], e); st[5] = _mm256_add_epi32(st[5], f);
    st[6] = _mm256_add_epi32(st[6], g); st[7] = _mm256_add_epi32(st[7], h);
}

TGT_AVX2 static int scan_avx2(const work_t *wk, uint32_t start, uint32_t count,
                              uint32_t *nonce_out, uint64_t *done) {
    const V8 bswapm = _mm256_setr_epi8(3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12,
                                       3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12);
    const V8 t7 = _mm256_set1_epi32((int)wk->target[7]);
    uint32_t i = 0;
    for (; i + 8 <= count; i += 8) {
        uint32_t n = start + i;
        V8 nv = _mm256_add_epi32(_mm256_set1_epi32((int)n), _mm256_setr_epi32(0,1,2,3,4,5,6,7));
        V8 w[16], st[8];
        w[0] = _mm256_set1_epi32((int)wk->tail[0]); w[1] = _mm256_set1_epi32((int)wk->tail[1]);
        w[2] = _mm256_set1_epi32((int)wk->tail[2]); w[3] = _mm256_shuffle_epi8(nv, bswapm);
        w[4] = _mm256_set1_epi32((int)0x80000000u);
        for (int k = 5; k < 15; k++) w[k] = _mm256_setzero_si256();
        w[15] = _mm256_set1_epi32(640);
        for (int k = 0; k < 8; k++) st[k] = _mm256_set1_epi32((int)wk->mid[k]);
        tf8(st, w);
        V8 w2[16], s2[8];
        for (int k = 0; k < 8; k++) w2[k] = st[k];
        w2[8] = _mm256_set1_epi32((int)0x80000000u);
        for (int k = 9; k < 15; k++) w2[k] = _mm256_setzero_si256();
        w2[15] = _mm256_set1_epi32(256);
        for (int k = 0; k < 8; k++) s2[k] = _mm256_set1_epi32((int)IV[k]);
        tf8(s2, w2);
        V8 h7 = _mm256_shuffle_epi8(s2[7], bswapm);
        V8 le = _mm256_cmpeq_epi32(_mm256_max_epu32(h7, t7), t7);   /* h7 <= t7 (unsigned) */
        int mask = _mm256_movemask_ps(_mm256_castsi256_ps(le));
        while (mask) {
            int lane = __builtin_ctz((unsigned)mask); mask &= mask - 1;
            uint32_t cand = n + (uint32_t)lane, hs[8];
            hash_state(tf_scalar, wk, cand, hs);
            if (state_meets_target(hs, wk->target)) { *nonce_out = cand; *done = (uint64_t)i + (uint64_t)lane + 1; return 1; }
        }
    }
    if (i < count) {
        uint64_t d2; int r = scan_generic(tf_scalar, wk, start + i, count - i, nonce_out, &d2);
        *done = i + d2; return r;
    }
    *done = count; return 0;
}

/* ---------------- x86 SHA-NI ---------------- */
#define TGT_SHA __attribute__((target("sha,sse4.1,ssse3")))
TGT_SHA static void tf_shani(uint32_t st[8], const uint32_t win[16]) {
    __m128i v[16];
    v[0] = _mm_loadu_si128((const __m128i *)(win));      v[1] = _mm_loadu_si128((const __m128i *)(win + 4));
    v[2] = _mm_loadu_si128((const __m128i *)(win + 8));  v[3] = _mm_loadu_si128((const __m128i *)(win + 12));
    for (int j = 4; j < 16; j++) {
        __m128i t = _mm_sha256msg1_epu32(v[j - 4], v[j - 3]);
        t = _mm_add_epi32(t, _mm_alignr_epi8(v[j - 1], v[j - 2], 4));
        v[j] = _mm_sha256msg2_epu32(t, v[j - 1]);
    }
    __m128i tmp = _mm_loadu_si128((const __m128i *)&st[0]);
    __m128i s1  = _mm_loadu_si128((const __m128i *)&st[4]);
    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    s1  = _mm_shuffle_epi32(s1, 0x1B);
    __m128i s0 = _mm_alignr_epi8(tmp, s1, 8);
    s1 = _mm_blend_epi16(s1, tmp, 0xF0);
    __m128i save0 = s0, save1 = s1;
#pragma GCC unroll 16
    for (int i = 0; i < 16; i++) {
        __m128i m = _mm_add_epi32(v[i], _mm_loadu_si128((const __m128i *)(K + 4 * i)));
        s1 = _mm_sha256rnds2_epu32(s1, s0, m);
        m = _mm_shuffle_epi32(m, 0x0E);
        s0 = _mm_sha256rnds2_epu32(s0, s1, m);
    }
    s0 = _mm_add_epi32(s0, save0); s1 = _mm_add_epi32(s1, save1);
    tmp = _mm_shuffle_epi32(s0, 0x1B);
    s1  = _mm_shuffle_epi32(s1, 0xB1);
    s0  = _mm_blend_epi16(tmp, s1, 0xF0);
    s1  = _mm_alignr_epi8(s1, tmp, 8);
    _mm_storeu_si128((__m128i *)&st[0], s0);
    _mm_storeu_si128((__m128i *)&st[4], s1);
}
/* Two independent hashes interleaved: hides the sha256rnds2 latency chain. */
TGT_SHA static void tf_shani2(uint32_t sa[8], const uint32_t wa[16], uint32_t sb[8], const uint32_t wb[16]) {
    __m128i va[16], vb[16];
    for (int i = 0; i < 4; i++) {
        va[i] = _mm_loadu_si128((const __m128i *)(wa + 4 * i));
        vb[i] = _mm_loadu_si128((const __m128i *)(wb + 4 * i));
    }
    for (int j = 4; j < 16; j++) {
        __m128i ta = _mm_sha256msg1_epu32(va[j - 4], va[j - 3]), tb = _mm_sha256msg1_epu32(vb[j - 4], vb[j - 3]);
        ta = _mm_add_epi32(ta, _mm_alignr_epi8(va[j - 1], va[j - 2], 4));
        tb = _mm_add_epi32(tb, _mm_alignr_epi8(vb[j - 1], vb[j - 2], 4));
        va[j] = _mm_sha256msg2_epu32(ta, va[j - 1]); vb[j] = _mm_sha256msg2_epu32(tb, vb[j - 1]);
    }
    __m128i ta = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&sa[0]), 0xB1);
    __m128i tb = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&sb[0]), 0xB1);
    __m128i a1 = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&sa[4]), 0x1B);
    __m128i b1 = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&sb[4]), 0x1B);
    __m128i a0 = _mm_alignr_epi8(ta, a1, 8), b0 = _mm_alignr_epi8(tb, b1, 8);
    a1 = _mm_blend_epi16(a1, ta, 0xF0); b1 = _mm_blend_epi16(b1, tb, 0xF0);
    __m128i sa0 = a0, sa1 = a1, sb0 = b0, sb1 = b1;
#pragma GCC unroll 16
    for (int i = 0; i < 16; i++) {
        __m128i k = _mm_loadu_si128((const __m128i *)(K + 4 * i));
        __m128i ma = _mm_add_epi32(va[i], k), mb = _mm_add_epi32(vb[i], k);
        a1 = _mm_sha256rnds2_epu32(a1, a0, ma); b1 = _mm_sha256rnds2_epu32(b1, b0, mb);
        ma = _mm_shuffle_epi32(ma, 0x0E); mb = _mm_shuffle_epi32(mb, 0x0E);
        a0 = _mm_sha256rnds2_epu32(a0, a1, ma); b0 = _mm_sha256rnds2_epu32(b0, b1, mb);
    }
    a0 = _mm_add_epi32(a0, sa0); a1 = _mm_add_epi32(a1, sa1); b0 = _mm_add_epi32(b0, sb0); b1 = _mm_add_epi32(b1, sb1);
    ta = _mm_shuffle_epi32(a0, 0x1B); tb = _mm_shuffle_epi32(b0, 0x1B);
    a1 = _mm_shuffle_epi32(a1, 0xB1); b1 = _mm_shuffle_epi32(b1, 0xB1);
    a0 = _mm_blend_epi16(ta, a1, 0xF0); b0 = _mm_blend_epi16(tb, b1, 0xF0);
    a1 = _mm_alignr_epi8(a1, ta, 8); b1 = _mm_alignr_epi8(b1, tb, 8);
    _mm_storeu_si128((__m128i *)&sa[0], a0); _mm_storeu_si128((__m128i *)&sa[4], a1);
    _mm_storeu_si128((__m128i *)&sb[0], b0); _mm_storeu_si128((__m128i *)&sb[4], b1);
}

TGT_SHA static int scan_shani(const work_t *wk, uint32_t start, uint32_t count,
                              uint32_t *nonce_out, uint64_t *done) {
    uint32_t i = 0, t7 = wk->target[7];
    for (; i + 2 <= count; i += 2) {
        uint32_t n0 = start + i, n1 = n0 + 1;
        uint32_t w0[16] = { wk->tail[0], wk->tail[1], wk->tail[2], bswap32(n0), 0x80000000u, 0,0,0,0,0,0,0,0,0,0, 640 };
        uint32_t w1[16] = { wk->tail[0], wk->tail[1], wk->tail[2], bswap32(n1), 0x80000000u, 0,0,0,0,0,0,0,0,0,0, 640 };
        uint32_t s0[8], s1[8];
        memcpy(s0, wk->mid, 32); memcpy(s1, wk->mid, 32);
        tf_shani2(s0, w0, s1, w1);
        uint32_t x0[16] = { s0[0], s0[1], s0[2], s0[3], s0[4], s0[5], s0[6], s0[7], 0x80000000u, 0,0,0,0,0,0, 256 };
        uint32_t x1[16] = { s1[0], s1[1], s1[2], s1[3], s1[4], s1[5], s1[6], s1[7], 0x80000000u, 0,0,0,0,0,0, 256 };
        uint32_t h0[8], h1[8];
        memcpy(h0, IV, 32); memcpy(h1, IV, 32);
        tf_shani2(h0, x0, h1, x1);
        if (bswap32(h0[7]) <= t7 && state_meets_target(h0, wk->target)) { *nonce_out = n0; *done = (uint64_t)i + 1; return 1; }
        if (bswap32(h1[7]) <= t7 && state_meets_target(h1, wk->target)) { *nonce_out = n1; *done = (uint64_t)i + 2; return 1; }
    }
    if (i < count) {
        uint64_t d2; int r = scan_generic(tf_shani, wk, start + i, count - i, nonce_out, &d2);
        *done = i + d2; return r;
    }
    *done = count; return 0;
}

static void cpuid_ex(uint32_t leaf, uint32_t sub, uint32_t r[4]) { __cpuid_count(leaf, sub, r[0], r[1], r[2], r[3]); }
static bool x86_has_avx2(void) {
    uint32_t r[4]; cpuid_ex(0, 0, r); if (r[0] < 7) return false;
    cpuid_ex(1, 0, r);
    if (!((r[2] >> 27) & 1) || !((r[2] >> 28) & 1)) return false;           /* OSXSAVE + AVX */
    uint32_t xlo, xhi; __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    if ((xlo & 6) != 6) return false;                                        /* YMM state enabled */
    cpuid_ex(7, 0, r); return (r[1] >> 5) & 1;
}
static bool x86_has_sha(void) {
    uint32_t r[4]; cpuid_ex(0, 0, r); if (r[0] < 7) return false;
    cpuid_ex(1, 0, r); bool sse41 = (r[2] >> 19) & 1, ssse3 = (r[2] >> 9) & 1;
    cpuid_ex(7, 0, r); return sse41 && ssse3 && ((r[1] >> 29) & 1);
}
#endif /* HAVE_X86 */

/* ---------------- ARMv8 SHA2 ---------------- */
#ifdef HAVE_ARM
#define TGT_ARM __attribute__((target("+crypto")))
TGT_ARM static void tf_arm(uint32_t st[8], const uint32_t win[16]) {
    uint32x4_t v[16];
    for (int i = 0; i < 4; i++) v[i] = vld1q_u32(win + 4 * i);
    for (int j = 4; j < 16; j++) v[j] = vsha256su1q_u32(vsha256su0q_u32(v[j - 4], v[j - 3]), v[j - 2], v[j - 1]);
    uint32x4_t s0 = vld1q_u32(st), s1 = vld1q_u32(st + 4), a = s0, b = s1;
    for (int i = 0; i < 16; i++) {
        uint32x4_t wk = vaddq_u32(v[i], vld1q_u32(K + 4 * i)), t = a;
        a = vsha256hq_u32(a, b, wk);
        b = vsha256h2q_u32(b, t, wk);
    }
    vst1q_u32(st, vaddq_u32(s0, a)); vst1q_u32(st + 4, vaddq_u32(s1, b));
}
TGT_ARM static int scan_arm(const work_t *wk, uint32_t start, uint32_t count,
                            uint32_t *nonce_out, uint64_t *done) {
    return scan_generic(tf_arm, wk, start, count, nonce_out, done);
}
#endif

/* ---------------- dispatch ---------------- */
bool algo_supported(algo_t a) {
    switch (a) {
    case ALGO_SCALAR: return true;
#ifdef HAVE_X86
    case ALGO_AVX2:  return x86_has_avx2();
    case ALGO_SHANI: return x86_has_sha();
#endif
#ifdef HAVE_ARM
    case ALGO_ARM_SHA2: return (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
#endif
    default: return false;
    }
}
algo_t algo_best(void) {
    if (algo_supported(ALGO_SHANI)) return ALGO_SHANI;
    if (algo_supported(ALGO_ARM_SHA2)) return ALGO_ARM_SHA2;
    if (algo_supported(ALGO_AVX2)) return ALGO_AVX2;
    return ALGO_SCALAR;
}
const char *algo_name(algo_t a) {
    static const char *n[] = { "scalar", "avx2", "sha-ni", "arm-sha2" };
    return a < ALGO_COUNT ? n[a] : "?";
}
int algo_parse(const char *s) {
    for (int i = 0; i < ALGO_COUNT; i++) if (!strcmp(s, algo_name((algo_t)i))) return i;
    if (!strcmp(s, "shani")) return ALGO_SHANI;
    return -1;
}

int scan_range(algo_t a, const work_t *w, uint32_t start, uint32_t count, uint32_t *nonce_out, uint64_t *done_out) {
    switch (a) {
#ifdef HAVE_X86
    case ALGO_AVX2:  return scan_avx2(w, start, count, nonce_out, done_out);
    case ALGO_SHANI: return scan_shani(w, start, count, nonce_out, done_out);
#endif
#ifdef HAVE_ARM
    case ALGO_ARM_SHA2: return scan_arm(w, start, count, nonce_out, done_out);
#endif
    default: return scan_generic(tf_scalar, w, start, count, nonce_out, done_out);
    }
}

/* ---------------- common helpers ---------------- */
static uint32_t load_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

void work_init(work_t *w, const uint8_t hdr[80], const uint32_t target[8]) {
    uint32_t blk[16];
    for (int i = 0; i < 16; i++) blk[i] = load_be32(hdr + 4 * i);
    memcpy(w->mid, IV, 32);
    tf_scalar(w->mid, blk);
    for (int i = 0; i < 3; i++) w->tail[i] = load_be32(hdr + 64 + 4 * i);
    memcpy(w->target, target, 32);
}

void sha256d(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint8_t buf[64], dig[32]; uint32_t st[8], w[16];
    for (int pass = 0; pass < 2; pass++) {
        const uint8_t *p = pass ? dig : data; size_t n = pass ? 32 : len, off = 0;
        memcpy(st, IV, 32);
        while (n - off >= 64) { for (int i = 0; i < 16; i++) w[i] = load_be32(p + off + 4 * i); tf_scalar(st, w); off += 64; }
        size_t rem = n - off; memset(buf, 0, 64); memcpy(buf, p + off, rem); buf[rem] = 0x80;
        if (rem >= 56) {
            for (int i = 0; i < 16; i++) w[i] = load_be32(buf + 4 * i);
            tf_scalar(st, w);
            memset(buf, 0, 64);
        }
        uint64_t bits = (uint64_t)n * 8;
        for (int i = 0; i < 8; i++) buf[63 - i] = (uint8_t)(bits >> (8 * i));
        for (int i = 0; i < 16; i++) w[i] = load_be32(buf + 4 * i);
        tf_scalar(st, w);
        for (int i = 0; i < 8; i++) { dig[4*i] = st[i] >> 24; dig[4*i+1] = st[i] >> 16; dig[4*i+2] = st[i] >> 8; dig[4*i+3] = st[i]; }
    }
    memcpy(out, dig, 32);
}

/* hash = 32 digest bytes; interpreted as a little-endian 256-bit integer. */
int hash_meets_target(const uint8_t hash[32], const uint32_t target[8]) {
    for (int i = 7; i >= 0; i--) {
        uint32_t h = (uint32_t)hash[4*i] | (uint32_t)hash[4*i+1] << 8 | (uint32_t)hash[4*i+2] << 16 | (uint32_t)hash[4*i+3] << 24;
        if (h > target[i]) return 0;
        if (h < target[i]) return 1;
    }
    return 1;
}

void diff_to_target(uint32_t target[8], double diff) {
    if (!(diff > 0)) diff = 1e-9;
    int k; uint64_t m;
    for (k = 6; k > 0 && diff > 1.0; k--) diff /= 4294967296.0;
    m = (uint64_t)(4294901760.0 / diff);
    if (m == 0 && k == 6) { memset(target, 0xff, 32); return; }
    memset(target, 0, 32);
    target[k] = (uint32_t)m; target[k + 1] = (uint32_t)(m >> 32);
}

void header_hash_with_nonce(const uint8_t hdr[80], uint32_t nonce, uint8_t out[32]) {
    uint8_t h[80]; memcpy(h, hdr, 76);
    h[76] = nonce & 255; h[77] = nonce >> 8; h[78] = nonce >> 16; h[79] = nonce >> 24;
    sha256d(h, 80, out);
}
