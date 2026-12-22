#include "baf_runtime.h"

#include <cstdint>

#if defined(__x86_64__)
// GCC's xmmintrin.h unconditionally includes mm_malloc.h, which pulls in
// hosted <stdlib.h> declarations that are unavailable under -ffreestanding.
#if defined(__GNUC__) && !defined(__clang__) && !defined(_MM_MALLOC_H_INCLUDED)
#define _MM_MALLOC_H_INCLUDED
#endif
#include <smmintrin.h>
#include <tmmintrin.h>
#include <wmmintrin.h>

namespace {

// Cached feature probe state: 0 = unprobed, 1 = absent, 2 = present.
int32_t g_aes_gcm_state = 0;

void secure_zero(void* ptr, uint64_t len) {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (uint64_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
}

bool probe_aes_gcm() {
    uint32_t eax = 1;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                 :
                 : "cc");
    // ECX: bit 1 = PCLMULQDQ, bit 9 = SSSE3, bit 19 = SSE4.1, bit 25 = AES.
    const uint32_t required = (1u << 1) | (1u << 9) | (1u << 19) | (1u << 25);
    return (ecx & required) == required;
}

#define BAF_AES_TARGET __attribute__((target("aes,pclmul,ssse3,sse4.1")))

BAF_AES_TARGET inline __m128i aes128_expand_step(__m128i key, __m128i keygen) {
    keygen = _mm_shuffle_epi32(keygen, _MM_SHUFFLE(3, 3, 3, 3));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    return _mm_xor_si128(key, keygen);
}

BAF_AES_TARGET inline void aes192_expand_step(__m128i* t1, __m128i* t2, __m128i t3) {
    t3 = _mm_shuffle_epi32(t3, 0x55);
    __m128i t4 = _mm_slli_si128(*t1, 4);
    *t1 = _mm_xor_si128(*t1, t4);
    t4 = _mm_slli_si128(t4, 4);
    *t1 = _mm_xor_si128(*t1, t4);
    t4 = _mm_slli_si128(t4, 4);
    *t1 = _mm_xor_si128(*t1, t4);
    *t1 = _mm_xor_si128(*t1, t3);
    t3 = _mm_shuffle_epi32(*t1, 0xff);
    t4 = _mm_slli_si128(*t2, 4);
    *t2 = _mm_xor_si128(*t2, t4);
    *t2 = _mm_xor_si128(*t2, t3);
}

BAF_AES_TARGET inline void aes256_expand_step1(__m128i* t1, __m128i t2) {
    t2 = _mm_shuffle_epi32(t2, 0xff);
    __m128i t4 = _mm_slli_si128(*t1, 4);
    *t1 = _mm_xor_si128(*t1, t4);
    t4 = _mm_slli_si128(t4, 4);
    *t1 = _mm_xor_si128(*t1, t4);
    t4 = _mm_slli_si128(t4, 4);
    *t1 = _mm_xor_si128(*t1, t4);
    *t1 = _mm_xor_si128(*t1, t2);
}

BAF_AES_TARGET inline void aes256_expand_step2(__m128i t1, __m128i* t3) {
    __m128i t4 = _mm_aeskeygenassist_si128(t1, 0x00);
    __m128i t2 = _mm_shuffle_epi32(t4, 0xaa);
    t4 = _mm_slli_si128(*t3, 4);
    *t3 = _mm_xor_si128(*t3, t4);
    t4 = _mm_slli_si128(t4, 4);
    *t3 = _mm_xor_si128(*t3, t4);
    t4 = _mm_slli_si128(t4, 4);
    *t3 = _mm_xor_si128(*t3, t4);
    *t3 = _mm_xor_si128(*t3, t2);
}

BAF_AES_TARGET inline __m128i aes_bswap_mask() {
    return _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
}

BAF_AES_TARGET inline __m128i aes_enc_one(const __m128i* rk, int64_t rounds, __m128i v) {
    v = _mm_xor_si128(v, _mm_loadu_si128(&rk[0]));
    for (int64_t r = 1; r < rounds; ++r) {
        v = _mm_aesenc_si128(v, _mm_loadu_si128(&rk[r]));
    }
    return _mm_aesenclast_si128(v, _mm_loadu_si128(&rk[rounds]));
}

BAF_AES_TARGET inline void aes_enc_four(const __m128i* rk, int64_t rounds,
                                        __m128i& b0, __m128i& b1, __m128i& b2, __m128i& b3) {
    __m128i k = _mm_loadu_si128(&rk[0]);
    b0 = _mm_xor_si128(b0, k);
    b1 = _mm_xor_si128(b1, k);
    b2 = _mm_xor_si128(b2, k);
    b3 = _mm_xor_si128(b3, k);
    for (int64_t r = 1; r < rounds; ++r) {
        k = _mm_loadu_si128(&rk[r]);
        b0 = _mm_aesenc_si128(b0, k);
        b1 = _mm_aesenc_si128(b1, k);
        b2 = _mm_aesenc_si128(b2, k);
        b3 = _mm_aesenc_si128(b3, k);
    }
    k = _mm_loadu_si128(&rk[rounds]);
    b0 = _mm_aesenclast_si128(b0, k);
    b1 = _mm_aesenclast_si128(b1, k);
    b2 = _mm_aesenclast_si128(b2, k);
    b3 = _mm_aesenclast_si128(b3, k);
}

// Carry-less 128x128 product (unreduced) of byte-swapped GHASH values.
BAF_AES_TARGET inline void clmul_128(__m128i a, __m128i b, __m128i& lo, __m128i& hi) {
    __m128i p00 = _mm_clmulepi64_si128(a, b, 0x00);
    __m128i p11 = _mm_clmulepi64_si128(a, b, 0x11);
    __m128i p01 = _mm_clmulepi64_si128(a, b, 0x01);
    __m128i p10 = _mm_clmulepi64_si128(a, b, 0x10);
    __m128i mid = _mm_xor_si128(p01, p10);
    lo = _mm_xor_si128(p00, _mm_slli_si128(mid, 8));
    hi = _mm_xor_si128(p11, _mm_srli_si128(mid, 8));
}

// Reduces a 256-bit reflected GHASH product modulo y^128 + y^127 + y^126 + y^121 + 1.
BAF_AES_TARGET inline __m128i ghash_reduce(__m128i lo, __m128i hi) {
    uint64_t t0 = static_cast<uint64_t>(_mm_extract_epi64(lo, 0));
    uint64_t t1 = static_cast<uint64_t>(_mm_extract_epi64(lo, 1));
    uint64_t t2 = static_cast<uint64_t>(_mm_extract_epi64(hi, 0));
    uint64_t t3 = static_cast<uint64_t>(_mm_extract_epi64(hi, 1));

    t1 ^= (t0 << 63) ^ (t0 << 62) ^ (t0 << 57);
    t2 ^= t0 ^ (t0 >> 1) ^ (t0 >> 2) ^ (t0 >> 7);

    t2 ^= (t1 << 63) ^ (t1 << 62) ^ (t1 << 57);
    t3 ^= t1 ^ (t1 >> 1) ^ (t1 >> 2) ^ (t1 >> 7);

    return _mm_set_epi64x(static_cast<int64_t>(t3), static_cast<int64_t>(t2));
}

BAF_AES_TARGET inline __m128i ghash_mul(__m128i a, __m128i b) {
    __m128i lo;
    __m128i hi;
    clmul_128(a, b, lo, hi);
    return ghash_reduce(lo, hi);
}

// Shifts the byte-swapped hash key H left by 1 bit modulo the reflected
// polynomial so clmul_128 + ghash_reduce yields exact NIST SP 800-38D GHASH.
BAF_AES_TARGET inline __m128i ghash_prep_h(__m128i h_bswap) {
    __m128i carry = _mm_srli_epi64(h_bswap, 63);
    __m128i msb = _mm_shuffle_epi32(h_bswap, 0xff);
    msb = _mm_srai_epi32(msb, 31);
    __m128i shifted = _mm_or_si128(_mm_slli_epi64(h_bswap, 1), _mm_slli_si128(carry, 8));
    __m128i poly = _mm_set_epi64x(static_cast<int64_t>(0xc200000000000000ULL), 1);
    return _mm_xor_si128(shifted, _mm_and_si128(msb, poly));
}

BAF_AES_TARGET inline __m128i ghash_update_four(__m128i state, const __m128i* hp,
                                                __m128i x0, __m128i x1, __m128i x2, __m128i x3) {
    __m128i l0, h0, l1, h1, l2, h2, l3, h3;
    clmul_128(_mm_xor_si128(state, x0), hp[3], l0, h0); // H^4
    clmul_128(x1, hp[2], l1, h1);                       // H^3
    clmul_128(x2, hp[1], l2, h2);                       // H^2
    clmul_128(x3, hp[0], l3, h3);                       // H^1
    __m128i lo = _mm_xor_si128(_mm_xor_si128(l0, l1), _mm_xor_si128(l2, l3));
    __m128i hi = _mm_xor_si128(_mm_xor_si128(h0, h1), _mm_xor_si128(h2, h3));
    return ghash_reduce(lo, hi);
}

BAF_AES_TARGET inline __m128i ghash_update_bytes(__m128i state, const __m128i* hp,
                                                 const uint8_t* data, int64_t len, __m128i bswap) {
    int64_t pos = 0;
    while (pos + 64 <= len) {
        __m128i x0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos)), bswap);
        __m128i x1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos + 16)), bswap);
        __m128i x2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos + 32)), bswap);
        __m128i x3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos + 48)), bswap);
        state = ghash_update_four(state, hp, x0, x1, x2, x3);
        pos += 64;
    }
    while (pos + 16 <= len) {
        __m128i x = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos)), bswap);
        state = ghash_mul(_mm_xor_si128(state, x), hp[0]);
        pos += 16;
    }
    if (pos < len) {
        uint8_t last[16] = {};
        for (int64_t i = 0; i < len - pos; ++i) {
            last[i] = data[pos + i];
        }
        __m128i x = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(last)), bswap);
        state = ghash_mul(_mm_xor_si128(state, x), hp[0]);
    }
    return state;
}

BAF_AES_TARGET inline __m128i ctr_block(__m128i nonce_base, uint32_t ctr) {
    return _mm_insert_epi32(nonce_base, static_cast<int32_t>(__builtin_bswap32(ctr)), 3);
}

BAF_AES_TARGET inline __m128i ghash_finish_lengths(__m128i state, const __m128i* hp,
                                                   int64_t aad_len, int64_t data_len) {
    uint64_t aad_bits = static_cast<uint64_t>(aad_len) << 3;
    uint64_t data_bits = static_cast<uint64_t>(data_len) << 3;
    __m128i len_blk = _mm_set_epi64x(static_cast<int64_t>(aad_bits), static_cast<int64_t>(data_bits));
    return ghash_mul(_mm_xor_si128(state, len_blk), hp[0]);
}

BAF_AES_TARGET void expand_enc_key_hw(const uint8_t* key, int64_t key_len, uint8_t* enc_keys) {
    __m128i* rk = reinterpret_cast<__m128i*>(enc_keys);
    if (key_len == 16) {
        __m128i k = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key));
        _mm_storeu_si128(&rk[0], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x01));
        _mm_storeu_si128(&rk[1], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x02));
        _mm_storeu_si128(&rk[2], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x04));
        _mm_storeu_si128(&rk[3], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x08));
        _mm_storeu_si128(&rk[4], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x10));
        _mm_storeu_si128(&rk[5], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x20));
        _mm_storeu_si128(&rk[6], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x40));
        _mm_storeu_si128(&rk[7], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x80));
        _mm_storeu_si128(&rk[8], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x1b));
        _mm_storeu_si128(&rk[9], k);
        k = aes128_expand_step(k, _mm_aeskeygenassist_si128(k, 0x36));
        _mm_storeu_si128(&rk[10], k);
        return;
    }
    if (key_len == 24) {
        uint8_t tail[16] = {};
        for (int i = 0; i < 8; ++i) tail[i] = key[16 + i];
        __m128i t1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key));
        __m128i t2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tail));
        secure_zero(tail, sizeof(tail));
        _mm_storeu_si128(&rk[0], t1);
        __m128i saved = t2;
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x01));
        _mm_storeu_si128(&rk[1], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(saved), _mm_castsi128_pd(t1), 0)));
        _mm_storeu_si128(&rk[2], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1), _mm_castsi128_pd(t2), 1)));
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x02));
        _mm_storeu_si128(&rk[3], t1);
        saved = t2;
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x04));
        _mm_storeu_si128(&rk[4], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(saved), _mm_castsi128_pd(t1), 0)));
        _mm_storeu_si128(&rk[5], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1), _mm_castsi128_pd(t2), 1)));
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x08));
        _mm_storeu_si128(&rk[6], t1);
        saved = t2;
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x10));
        _mm_storeu_si128(&rk[7], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(saved), _mm_castsi128_pd(t1), 0)));
        _mm_storeu_si128(&rk[8], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1), _mm_castsi128_pd(t2), 1)));
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x20));
        _mm_storeu_si128(&rk[9], t1);
        saved = t2;
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x40));
        _mm_storeu_si128(&rk[10], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(saved), _mm_castsi128_pd(t1), 0)));
        _mm_storeu_si128(&rk[11], _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(t1), _mm_castsi128_pd(t2), 1)));
        aes192_expand_step(&t1, &t2, _mm_aeskeygenassist_si128(t2, 0x80));
        _mm_storeu_si128(&rk[12], t1);
        return;
    }
    // AES-256 (key_len == 32)
    __m128i t1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key));
    __m128i t3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key + 16));
    _mm_storeu_si128(&rk[0], t1);
    _mm_storeu_si128(&rk[1], t3);
    aes256_expand_step1(&t1, _mm_aeskeygenassist_si128(t3, 0x01));
    _mm_storeu_si128(&rk[2], t1);
    aes256_expand_step2(t1, &t3);
    _mm_storeu_si128(&rk[3], t3);
    aes256_expand_step1(&t1, _mm_aeskeygenassist_si128(t3, 0x02));
    _mm_storeu_si128(&rk[4], t1);
    aes256_expand_step2(t1, &t3);
    _mm_storeu_si128(&rk[5], t3);
    aes256_expand_step1(&t1, _mm_aeskeygenassist_si128(t3, 0x04));
    _mm_storeu_si128(&rk[6], t1);
    aes256_expand_step2(t1, &t3);
    _mm_storeu_si128(&rk[7], t3);
    aes256_expand_step1(&t1, _mm_aeskeygenassist_si128(t3, 0x08));
    _mm_storeu_si128(&rk[8], t1);
    aes256_expand_step2(t1, &t3);
    _mm_storeu_si128(&rk[9], t3);
    aes256_expand_step1(&t1, _mm_aeskeygenassist_si128(t3, 0x10));
    _mm_storeu_si128(&rk[10], t1);
    aes256_expand_step2(t1, &t3);
    _mm_storeu_si128(&rk[11], t3);
    aes256_expand_step1(&t1, _mm_aeskeygenassist_si128(t3, 0x20));
    _mm_storeu_si128(&rk[12], t1);
    aes256_expand_step2(t1, &t3);
    _mm_storeu_si128(&rk[13], t3);
    aes256_expand_step1(&t1, _mm_aeskeygenassist_si128(t3, 0x40));
    _mm_storeu_si128(&rk[14], t1);
}

BAF_AES_TARGET void expand_dec_key_hw(const uint8_t* enc_keys, int64_t rounds, uint8_t* dec_keys) {
    const __m128i* erk = reinterpret_cast<const __m128i*>(enc_keys);
    __m128i* drk = reinterpret_cast<__m128i*>(dec_keys);
    _mm_storeu_si128(&drk[0], _mm_loadu_si128(&erk[rounds]));
    for (int64_t i = 1; i < rounds; ++i) {
        _mm_storeu_si128(&drk[i], _mm_aesimc_si128(_mm_loadu_si128(&erk[rounds - i])));
    }
    _mm_storeu_si128(&drk[rounds], _mm_loadu_si128(&erk[0]));
}

BAF_AES_TARGET void encrypt_block_hw(const uint8_t* enc_keys, int64_t rounds, uint8_t* dst, const uint8_t* src) {
    const __m128i* rk = reinterpret_cast<const __m128i*>(enc_keys);
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
    v = aes_enc_one(rk, rounds, v);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v);
}

BAF_AES_TARGET void decrypt_block_hw(const uint8_t* dec_keys, int64_t rounds, uint8_t* dst, const uint8_t* src) {
    const __m128i* rk = reinterpret_cast<const __m128i*>(dec_keys);
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
    v = _mm_xor_si128(v, _mm_loadu_si128(&rk[0]));
    for (int64_t r = 1; r < rounds; ++r) {
        v = _mm_aesdec_si128(v, _mm_loadu_si128(&rk[r]));
    }
    v = _mm_aesdeclast_si128(v, _mm_loadu_si128(&rk[rounds]));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v);
}

BAF_AES_TARGET void gcm_init_hw(const uint8_t* enc_keys, int64_t rounds, uint8_t* h_powers) {
    const __m128i* rk = reinterpret_cast<const __m128i*>(enc_keys);
    __m128i* hp = reinterpret_cast<__m128i*>(h_powers);
    __m128i h_raw = aes_enc_one(rk, rounds, _mm_setzero_si128());
    __m128i h1 = ghash_prep_h(_mm_shuffle_epi8(h_raw, aes_bswap_mask()));
    __m128i h2 = ghash_mul(h1, h1);
    __m128i h3 = ghash_mul(h2, h1);
    __m128i h4 = ghash_mul(h3, h1);
    _mm_storeu_si128(&hp[0], h1);
    _mm_storeu_si128(&hp[1], h2);
    _mm_storeu_si128(&hp[2], h3);
    _mm_storeu_si128(&hp[3], h4);
}

BAF_AES_TARGET void gcm_seal_hw(const uint8_t* enc_keys, int64_t rounds, const uint8_t* h_powers,
                                const uint8_t* nonce, const uint8_t* aad, int64_t aad_len,
                                const uint8_t* pt, int64_t pt_len, uint8_t* ct, uint8_t* tag) {
    const __m128i* rk = reinterpret_cast<const __m128i*>(enc_keys);
    __m128i hp[4] = {
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers + 16)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers + 32)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers + 48)),
    };
    __m128i bswap = aes_bswap_mask();

    uint8_t j0_bytes[16];
    for (int i = 0; i < 12; ++i) j0_bytes[i] = nonce[i];
    j0_bytes[12] = 0;
    j0_bytes[13] = 0;
    j0_bytes[14] = 0;
    j0_bytes[15] = 1;
    __m128i nonce_base = _mm_loadu_si128(reinterpret_cast<const __m128i*>(j0_bytes));
    __m128i mask = aes_enc_one(rk, rounds, nonce_base);

    // Consume all AAD before writing ciphertext so AAD may alias dst.
    __m128i ghash = _mm_setzero_si128();
    if (aad_len > 0) {
        ghash = ghash_update_bytes(ghash, hp, aad, aad_len, bswap);
    }

    uint32_t ctr = 2;
    int64_t pos = 0;
    while (pos + 64 <= pt_len) {
        __m128i b0 = ctr_block(nonce_base, ctr);
        __m128i b1 = ctr_block(nonce_base, ctr + 1);
        __m128i b2 = ctr_block(nonce_base, ctr + 2);
        __m128i b3 = ctr_block(nonce_base, ctr + 3);
        ctr += 4;
        aes_enc_four(rk, rounds, b0, b1, b2, b3);
        __m128i c0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pt + pos)), b0);
        __m128i c1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pt + pos + 16)), b1);
        __m128i c2 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pt + pos + 32)), b2);
        __m128i c3 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pt + pos + 48)), b3);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ct + pos), c0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ct + pos + 16), c1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ct + pos + 32), c2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ct + pos + 48), c3);
        ghash = ghash_update_four(ghash, hp,
                                  _mm_shuffle_epi8(c0, bswap),
                                  _mm_shuffle_epi8(c1, bswap),
                                  _mm_shuffle_epi8(c2, bswap),
                                  _mm_shuffle_epi8(c3, bswap));
        pos += 64;
    }
    while (pos + 16 <= pt_len) {
        __m128i ks = aes_enc_one(rk, rounds, ctr_block(nonce_base, ctr++));
        __m128i c = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pt + pos)), ks);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ct + pos), c);
        ghash = ghash_mul(_mm_xor_si128(ghash, _mm_shuffle_epi8(c, bswap)), hp[0]);
        pos += 16;
    }
    if (pos < pt_len) {
        uint8_t ks_bytes[16];
        __m128i ks = aes_enc_one(rk, rounds, ctr_block(nonce_base, ctr));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ks_bytes), ks);
        uint8_t last[16] = {};
        for (int64_t i = 0; i < pt_len - pos; ++i) {
            uint8_t cb = static_cast<uint8_t>(pt[pos + i] ^ ks_bytes[i]);
            ct[pos + i] = cb;
            last[i] = cb;
        }
        __m128i x = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(last)), bswap);
        ghash = ghash_mul(_mm_xor_si128(ghash, x), hp[0]);
        secure_zero(ks_bytes, sizeof(ks_bytes));
    }

    ghash = ghash_finish_lengths(ghash, hp, aad_len, pt_len);
    __m128i out_tag = _mm_xor_si128(_mm_shuffle_epi8(ghash, bswap), mask);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(tag), out_tag);
    secure_zero(j0_bytes, sizeof(j0_bytes));
}

BAF_AES_TARGET bool gcm_open_hw(const uint8_t* enc_keys, int64_t rounds, const uint8_t* h_powers,
                                const uint8_t* nonce, const uint8_t* aad, int64_t aad_len,
                                const uint8_t* ct, int64_t ct_len, const uint8_t* tag, uint8_t* pt) {
    const __m128i* rk = reinterpret_cast<const __m128i*>(enc_keys);
    __m128i hp[4] = {
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers + 16)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers + 32)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_powers + 48)),
    };
    __m128i bswap = aes_bswap_mask();

    uint8_t j0_bytes[16];
    for (int i = 0; i < 12; ++i) j0_bytes[i] = nonce[i];
    j0_bytes[12] = 0;
    j0_bytes[13] = 0;
    j0_bytes[14] = 0;
    j0_bytes[15] = 1;
    __m128i nonce_base = _mm_loadu_si128(reinterpret_cast<const __m128i*>(j0_bytes));
    __m128i mask = aes_enc_one(rk, rounds, nonce_base);

    __m128i ghash = _mm_setzero_si128();
    if (aad_len > 0) {
        ghash = ghash_update_bytes(ghash, hp, aad, aad_len, bswap);
    }
    if (ct_len > 0) {
        ghash = ghash_update_bytes(ghash, hp, ct, ct_len, bswap);
    }
    ghash = ghash_finish_lengths(ghash, hp, aad_len, ct_len);

    uint8_t expected[16];
    _mm_storeu_si128(reinterpret_cast<__m128i*>(expected),
                     _mm_xor_si128(_mm_shuffle_epi8(ghash, bswap), mask));
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) {
        diff |= static_cast<uint8_t>(expected[i] ^ tag[i]);
    }
    secure_zero(expected, sizeof(expected));
    if (diff != 0) {
        secure_zero(j0_bytes, sizeof(j0_bytes));
        return false;
    }

    uint32_t ctr = 2;
    int64_t pos = 0;
    while (pos + 64 <= ct_len) {
        __m128i b0 = ctr_block(nonce_base, ctr);
        __m128i b1 = ctr_block(nonce_base, ctr + 1);
        __m128i b2 = ctr_block(nonce_base, ctr + 2);
        __m128i b3 = ctr_block(nonce_base, ctr + 3);
        ctr += 4;
        aes_enc_four(rk, rounds, b0, b1, b2, b3);
        __m128i p0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ct + pos)), b0);
        __m128i p1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ct + pos + 16)), b1);
        __m128i p2 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ct + pos + 32)), b2);
        __m128i p3 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ct + pos + 48)), b3);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(pt + pos), p0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(pt + pos + 16), p1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(pt + pos + 32), p2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(pt + pos + 48), p3);
        pos += 64;
    }
    while (pos + 16 <= ct_len) {
        __m128i ks = aes_enc_one(rk, rounds, ctr_block(nonce_base, ctr++));
        __m128i p = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ct + pos)), ks);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(pt + pos), p);
        pos += 16;
    }
    if (pos < ct_len) {
        uint8_t ks_bytes[16];
        __m128i ks = aes_enc_one(rk, rounds, ctr_block(nonce_base, ctr));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ks_bytes), ks);
        for (int64_t i = 0; i < ct_len - pos; ++i) {
            pt[pos + i] = static_cast<uint8_t>(ct[pos + i] ^ ks_bytes[i]);
        }
        secure_zero(ks_bytes, sizeof(ks_bytes));
    }
    secure_zero(j0_bytes, sizeof(j0_bytes));
    return true;
}

} // namespace

extern "C" bool baf_crypto_has_aes_gcm(void) {
    int32_t s = __atomic_load_n(&g_aes_gcm_state, __ATOMIC_RELAXED);
    if (s == 0) {
        s = probe_aes_gcm() ? 2 : 1;
        __atomic_store_n(&g_aes_gcm_state, s, __ATOMIC_RELAXED);
    }
    return s == 2;
}

extern "C" void baf_crypto_aes_expand_enc_key(uint64_t key_addr, int64_t key_len, uint64_t enc_keys_addr) {
    expand_enc_key_hw(reinterpret_cast<const uint8_t*>(key_addr), key_len,
                      reinterpret_cast<uint8_t*>(enc_keys_addr));
}

extern "C" void baf_crypto_aes_expand_dec_key(uint64_t enc_keys_addr, int64_t rounds, uint64_t dec_keys_addr) {
    expand_dec_key_hw(reinterpret_cast<const uint8_t*>(enc_keys_addr), rounds,
                      reinterpret_cast<uint8_t*>(dec_keys_addr));
}

extern "C" void baf_crypto_aes_encrypt_block(uint64_t enc_keys_addr, int64_t rounds,
                                             uint64_t dst_addr, uint64_t src_addr) {
    encrypt_block_hw(reinterpret_cast<const uint8_t*>(enc_keys_addr), rounds,
                     reinterpret_cast<uint8_t*>(dst_addr),
                     reinterpret_cast<const uint8_t*>(src_addr));
}

extern "C" void baf_crypto_aes_decrypt_block(uint64_t dec_keys_addr, int64_t rounds,
                                             uint64_t dst_addr, uint64_t src_addr) {
    decrypt_block_hw(reinterpret_cast<const uint8_t*>(dec_keys_addr), rounds,
                     reinterpret_cast<uint8_t*>(dst_addr),
                     reinterpret_cast<const uint8_t*>(src_addr));
}

extern "C" void baf_crypto_aes_gcm_init(uint64_t enc_keys_addr, int64_t rounds, uint64_t h_powers_addr) {
    gcm_init_hw(reinterpret_cast<const uint8_t*>(enc_keys_addr), rounds,
                reinterpret_cast<uint8_t*>(h_powers_addr));
}

extern "C" void baf_crypto_aes_gcm_seal(uint64_t enc_keys_addr, int64_t rounds, uint64_t h_powers_addr,
                                        uint64_t nonce_addr, uint64_t aad_addr, int64_t aad_len,
                                        uint64_t pt_addr, int64_t pt_len, uint64_t ct_addr, uint64_t tag_addr) {
    gcm_seal_hw(reinterpret_cast<const uint8_t*>(enc_keys_addr), rounds,
                reinterpret_cast<const uint8_t*>(h_powers_addr),
                reinterpret_cast<const uint8_t*>(nonce_addr),
                reinterpret_cast<const uint8_t*>(aad_addr), aad_len,
                reinterpret_cast<const uint8_t*>(pt_addr), pt_len,
                reinterpret_cast<uint8_t*>(ct_addr),
                reinterpret_cast<uint8_t*>(tag_addr));
}

extern "C" bool baf_crypto_aes_gcm_open(uint64_t enc_keys_addr, int64_t rounds, uint64_t h_powers_addr,
                                        uint64_t nonce_addr, uint64_t aad_addr, int64_t aad_len,
                                        uint64_t ct_addr, int64_t ct_len, uint64_t tag_addr, uint64_t pt_addr) {
    return gcm_open_hw(reinterpret_cast<const uint8_t*>(enc_keys_addr), rounds,
                       reinterpret_cast<const uint8_t*>(h_powers_addr),
                       reinterpret_cast<const uint8_t*>(nonce_addr),
                       reinterpret_cast<const uint8_t*>(aad_addr), aad_len,
                       reinterpret_cast<const uint8_t*>(ct_addr), ct_len,
                       reinterpret_cast<const uint8_t*>(tag_addr),
                       reinterpret_cast<uint8_t*>(pt_addr));
}

#else

extern "C" bool baf_crypto_has_aes_gcm(void) {
    return false;
}

extern "C" void baf_crypto_aes_expand_enc_key(uint64_t, int64_t, uint64_t) {}
extern "C" void baf_crypto_aes_expand_dec_key(uint64_t, int64_t, uint64_t) {}
extern "C" void baf_crypto_aes_encrypt_block(uint64_t, int64_t, uint64_t, uint64_t) {}
extern "C" void baf_crypto_aes_decrypt_block(uint64_t, int64_t, uint64_t, uint64_t) {}
extern "C" void baf_crypto_aes_gcm_init(uint64_t, int64_t, uint64_t) {}
extern "C" void baf_crypto_aes_gcm_seal(uint64_t, int64_t, uint64_t, uint64_t, uint64_t, int64_t,
                                        uint64_t, int64_t, uint64_t, uint64_t) {}
extern "C" bool baf_crypto_aes_gcm_open(uint64_t, int64_t, uint64_t, uint64_t, uint64_t, int64_t,
                                        uint64_t, int64_t, uint64_t, uint64_t) {
    return false;
}

#endif
