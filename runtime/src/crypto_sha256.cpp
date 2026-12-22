#include "baf_runtime.h"
#include "sys_internal.hpp"

#include <cstdint>

#if defined(__x86_64__)
// GCC's xmmintrin.h unconditionally includes mm_malloc.h, which pulls in
// hosted <stdlib.h> declarations that are unavailable under -ffreestanding.
#if defined(__GNUC__) && !defined(__clang__) && !defined(_MM_MALLOC_H_INCLUDED)
#define _MM_MALLOC_H_INCLUDED
#endif
#include <tmmintrin.h>
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(__x86_64__) || defined(__aarch64__)

namespace {

constexpr uint32_t kSha256Init[8] = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

// FIPS 180-4, section 4.2.2.
alignas(16) constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

void secure_zero(void* ptr, uint64_t len) {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (uint64_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
}

void put_be32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v >> 24);
    dst[1] = static_cast<uint8_t>(v >> 16);
    dst[2] = static_cast<uint8_t>(v >> 8);
    dst[3] = static_cast<uint8_t>(v);
}

void put_be64(uint8_t* dst, uint64_t v) {
    dst[0] = static_cast<uint8_t>(v >> 56);
    dst[1] = static_cast<uint8_t>(v >> 48);
    dst[2] = static_cast<uint8_t>(v >> 40);
    dst[3] = static_cast<uint8_t>(v >> 32);
    dst[4] = static_cast<uint8_t>(v >> 24);
    dst[5] = static_cast<uint8_t>(v >> 16);
    dst[6] = static_cast<uint8_t>(v >> 8);
    dst[7] = static_cast<uint8_t>(v);
}

void copy_bytes(uint8_t* dst, const uint8_t* src, int64_t len) {
    for (int64_t i = 0; i < len; ++i) {
        dst[i] = src[i];
    }
}

void zero_bytes(uint8_t* dst, int64_t len) {
    for (int64_t i = 0; i < len; ++i) {
        dst[i] = 0;
    }
}

#if defined(__x86_64__)

// Cached feature probe state: 0 = unprobed, 1 = absent, 2 = present.
int32_t g_sha256_state = 0;

bool probe_sha256() {
    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                 :
                 : "cc");
    if (eax < 7) {
        return false;
    }
    eax = 1;
    ecx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                 :
                 : "cc");
    // ECX bit 9 = SSSE3.
    if ((ecx & (1u << 9)) == 0) {
        return false;
    }
    eax = 7;
    ecx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                 :
                 : "cc");
    // EBX bit 29 = SHA.
    return (ebx & (1u << 29)) != 0;
}

#define BAF_SHA256_TARGET __attribute__((target("sha,ssse3")))

BAF_SHA256_TARGET inline __m128i sha256_be_mask() {
    return _mm_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);
}

// Convert linear state [A,B,C,D], [E,F,G,H] to SHA-NI layout [F,E,B,A], [H,G,D,C].
BAF_SHA256_TARGET inline void state_to_ni(__m128i abcd, __m128i efgh, __m128i& s0, __m128i& s1) {
    __m128i tmp = _mm_shuffle_epi32(abcd, 0xB1); // [B, A, D, C]
    __m128i rev = _mm_shuffle_epi32(efgh, 0x1B); // [H, G, F, E]
    s0 = _mm_alignr_epi8(tmp, rev, 8);           // [F, E, B, A]
    s1 = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(rev), _mm_castsi128_pd(tmp), 0x2)); // [H, G, D, C]
}

// Convert SHA-NI layout [F,E,B,A], [H,G,D,C] to linear state [A,B,C,D], [E,F,G,H].
BAF_SHA256_TARGET inline void ni_to_state(__m128i s0, __m128i s1, __m128i& abcd, __m128i& efgh) {
    __m128i tmp = _mm_shuffle_epi32(s0, 0x1B); // [A, B, E, F]
    __m128i rev = _mm_shuffle_epi32(s1, 0xB1); // [G, H, C, D]
    abcd = _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(tmp), _mm_castsi128_pd(rev), 0x2)); // [A, B, C, D]
    efgh = _mm_alignr_epi8(rev, tmp, 8);       // [E, F, G, H]
}

BAF_SHA256_TARGET inline void sha256_round4_ni(__m128i& s0, __m128i& s1, __m128i msg, const uint32_t* k) {
    __m128i mk = _mm_add_epi32(msg, _mm_load_si128(reinterpret_cast<const __m128i*>(k)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, mk);
    mk = _mm_shuffle_epi32(mk, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, mk);
}

BAF_SHA256_TARGET inline void sha256_compress_msg_ni(__m128i& s0, __m128i& s1,
                                                     __m128i m0, __m128i m1, __m128i m2, __m128i m3) {
    const __m128i abef_save = s0;
    const __m128i cdgh_save = s1;

    // Rounds 0..3
    __m128i msg = _mm_add_epi32(m0, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 0)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);

    // Rounds 4..7
    msg = _mm_add_epi32(m1, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 4)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m0 = _mm_sha256msg1_epu32(m0, m1);

    // Rounds 8..11
    msg = _mm_add_epi32(m2, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 8)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m1 = _mm_sha256msg1_epu32(m1, m2);

    // Rounds 12..15
    msg = _mm_add_epi32(m3, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 12)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m0 = _mm_sha256msg2_epu32(_mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4)), m3);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m2 = _mm_sha256msg1_epu32(m2, m3);

    // Rounds 16..19
    msg = _mm_add_epi32(m0, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 16)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m1 = _mm_sha256msg2_epu32(_mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4)), m0);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m3 = _mm_sha256msg1_epu32(m3, m0);

    // Rounds 20..23
    msg = _mm_add_epi32(m1, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 20)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m2 = _mm_sha256msg2_epu32(_mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4)), m1);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m0 = _mm_sha256msg1_epu32(m0, m1);

    // Rounds 24..27
    msg = _mm_add_epi32(m2, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 24)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m3 = _mm_sha256msg2_epu32(_mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4)), m2);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m1 = _mm_sha256msg1_epu32(m1, m2);

    // Rounds 28..31
    msg = _mm_add_epi32(m3, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 28)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m0 = _mm_sha256msg2_epu32(_mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4)), m3);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m2 = _mm_sha256msg1_epu32(m2, m3);

    // Rounds 32..35
    msg = _mm_add_epi32(m0, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 32)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m1 = _mm_sha256msg2_epu32(_mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4)), m0);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m3 = _mm_sha256msg1_epu32(m3, m0);

    // Rounds 36..39
    msg = _mm_add_epi32(m1, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 36)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m2 = _mm_sha256msg2_epu32(_mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4)), m1);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m0 = _mm_sha256msg1_epu32(m0, m1);

    // Rounds 40..43
    msg = _mm_add_epi32(m2, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 40)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m3 = _mm_sha256msg2_epu32(_mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4)), m2);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m1 = _mm_sha256msg1_epu32(m1, m2);

    // Rounds 44..47
    msg = _mm_add_epi32(m3, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 44)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m0 = _mm_sha256msg2_epu32(_mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4)), m3);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m2 = _mm_sha256msg1_epu32(m2, m3);

    // Rounds 48..51
    msg = _mm_add_epi32(m0, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 48)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m1 = _mm_sha256msg2_epu32(_mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4)), m0);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);
    m3 = _mm_sha256msg1_epu32(m3, m0);

    // Rounds 52..55
    msg = _mm_add_epi32(m1, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 52)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m2 = _mm_sha256msg2_epu32(_mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4)), m1);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);

    // Rounds 56..59
    msg = _mm_add_epi32(m2, _mm_load_si128(reinterpret_cast<const __m128i*>(kSha256K + 56)));
    s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
    m3 = _mm_sha256msg2_epu32(_mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4)), m2);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    s0 = _mm_sha256rnds2_epu32(s0, s1, msg);

    // Rounds 60..63
    sha256_round4_ni(s0, s1, m3, kSha256K + 60);

    s0 = _mm_add_epi32(s0, abef_save);
    s1 = _mm_add_epi32(s1, cdgh_save);
}

BAF_SHA256_TARGET inline void sha256_compress_bytes_ni(__m128i& s0, __m128i& s1,
                                                       const uint8_t* block, __m128i shuf_mask) {
    __m128i m0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 0)), shuf_mask);
    __m128i m1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16)), shuf_mask);
    __m128i m2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 32)), shuf_mask);
    __m128i m3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 48)), shuf_mask);
    sha256_compress_msg_ni(s0, s1, m0, m1, m2, m3);
}

BAF_SHA256_TARGET void sha256_blocks_hw(uint32_t* state, const uint8_t* data, int64_t num_blocks) {
    const __m128i shuf_mask = sha256_be_mask();
    __m128i s0;
    __m128i s1;
    state_to_ni(_mm_loadu_si128(reinterpret_cast<const __m128i*>(state)),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(state + 4)),
                s0, s1);

    for (int64_t i = 0; i < num_blocks; ++i) {
        sha256_compress_bytes_ni(s0, s1, data, shuf_mask);
        data += 64;
    }

    __m128i abcd;
    __m128i efgh;
    ni_to_state(s0, s1, abcd, efgh);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state), abcd);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state + 4), efgh);
}

BAF_SHA256_TARGET void sha256_hash_to_bytes_ni(const uint8_t* data, int64_t len, uint8_t out[32],
                                               __m128i shuf_mask) {
    __m128i s0;
    __m128i s1;
    state_to_ni(_mm_loadu_si128(reinterpret_cast<const __m128i*>(kSha256Init)),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(kSha256Init + 4)),
                s0, s1);
    int64_t pos = 0;
    while (len - pos >= 64) {
        sha256_compress_bytes_ni(s0, s1, data + pos, shuf_mask);
        pos += 64;
    }
    uint8_t tail[128] = {};
    const int64_t rem = len - pos;
    if (rem > 0) {
        copy_bytes(tail, data + pos, rem);
    }
    tail[rem] = 0x80;
    const uint64_t bits = static_cast<uint64_t>(len) << 3;
    if (rem >= 56) {
        put_be64(tail + 120, bits);
        sha256_compress_bytes_ni(s0, s1, tail, shuf_mask);
        sha256_compress_bytes_ni(s0, s1, tail + 64, shuf_mask);
    } else {
        put_be64(tail + 56, bits);
        sha256_compress_bytes_ni(s0, s1, tail, shuf_mask);
    }
    __m128i abcd;
    __m128i efgh;
    ni_to_state(s0, s1, abcd, efgh);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_shuffle_epi8(abcd, shuf_mask));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 16), _mm_shuffle_epi8(efgh, shuf_mask));
    secure_zero(tail, sizeof(tail));
}

BAF_SHA256_TARGET void sha256_pbkdf2_hw(const uint8_t* password, int64_t password_len,
                                        const uint8_t* salt, int64_t salt_len,
                                        int64_t iterations,
                                        uint8_t* out, int64_t out_len) {
    const __m128i shuf_mask = sha256_be_mask();
    const __m128i init_abcd = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kSha256Init));
    const __m128i init_efgh = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kSha256Init + 4));
    __m128i init_s0;
    __m128i init_s1;
    state_to_ni(init_abcd, init_efgh, init_s0, init_s1);

    uint8_t key_block[64] = {};
    if (password_len > 64) {
        sha256_hash_to_bytes_ni(password, password_len, key_block, shuf_mask);
    } else if (password_len > 0) {
        copy_bytes(key_block, password, password_len);
    }

    uint8_t pad[64];
    for (int i = 0; i < 64; ++i) {
        pad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36u);
    }
    __m128i inner_s0 = init_s0;
    __m128i inner_s1 = init_s1;
    sha256_compress_bytes_ni(inner_s0, inner_s1, pad, shuf_mask);

    for (int i = 0; i < 64; ++i) {
        pad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5cu);
    }
    __m128i outer_s0 = init_s0;
    __m128i outer_s1 = init_s1;
    sha256_compress_bytes_ni(outer_s0, outer_s1, pad, shuf_mask);

    secure_zero(key_block, sizeof(key_block));
    secure_zero(pad, sizeof(pad));

    // Pre-absorb full 64-byte blocks of salt into the inner midstate.
    __m128i salt_s0 = inner_s0;
    __m128i salt_s1 = inner_s1;
    int64_t salt_pos = 0;
    while (salt_len - salt_pos >= 64) {
        sha256_compress_bytes_ni(salt_s0, salt_s1, salt + salt_pos, shuf_mask);
        salt_pos += 64;
    }
    const int64_t salt_rem = salt_len - salt_pos;
    const uint64_t first_bits = (64ULL + static_cast<uint64_t>(salt_len) + 4ULL) << 3;

    // Constant padding words for hashing a 32-byte digest after a 64-byte HMAC pad (96 bytes = 768 bits).
    const __m128i pad2 = _mm_setr_epi32(static_cast<int32_t>(0x80000000u), 0, 0, 0);
    const __m128i pad3 = _mm_setr_epi32(0, 0, 0, 768);

    uint8_t final_buf[128];
    uint8_t digest[32];
    int64_t out_pos = 0;
    uint32_t block_idx = 1;

    while (out_pos < out_len) {
        zero_bytes(final_buf, sizeof(final_buf));
        if (salt_rem > 0) {
            copy_bytes(final_buf, salt + salt_pos, salt_rem);
        }
        put_be32(final_buf + salt_rem, block_idx);
        final_buf[salt_rem + 4] = 0x80;

        __m128i s0 = salt_s0;
        __m128i s1 = salt_s1;
        if (salt_rem >= 52) {
            put_be64(final_buf + 120, first_bits);
            sha256_compress_bytes_ni(s0, s1, final_buf, shuf_mask);
            sha256_compress_bytes_ni(s0, s1, final_buf + 64, shuf_mask);
        } else {
            put_be64(final_buf + 56, first_bits);
            sha256_compress_bytes_ni(s0, s1, final_buf, shuf_mask);
        }

        __m128i m0;
        __m128i m1;
        ni_to_state(s0, s1, m0, m1);

        s0 = outer_s0;
        s1 = outer_s1;
        sha256_compress_msg_ni(s0, s1, m0, m1, pad2, pad3);

        __m128i u0;
        __m128i u1;
        ni_to_state(s0, s1, u0, u1);
        __m128i acc0 = u0;
        __m128i acc1 = u1;

        for (int64_t iter = 1; iter < iterations; ++iter) {
            s0 = inner_s0;
            s1 = inner_s1;
            sha256_compress_msg_ni(s0, s1, u0, u1, pad2, pad3);
            ni_to_state(s0, s1, m0, m1);

            s0 = outer_s0;
            s1 = outer_s1;
            sha256_compress_msg_ni(s0, s1, m0, m1, pad2, pad3);
            ni_to_state(s0, s1, u0, u1);

            acc0 = _mm_xor_si128(acc0, u0);
            acc1 = _mm_xor_si128(acc1, u1);
        }

        _mm_storeu_si128(reinterpret_cast<__m128i*>(digest), _mm_shuffle_epi8(acc0, shuf_mask));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(digest + 16), _mm_shuffle_epi8(acc1, shuf_mask));
        int64_t chunk = out_len - out_pos;
        if (chunk > 32) {
            chunk = 32;
        }
        copy_bytes(out + out_pos, digest, chunk);
        out_pos += chunk;
        ++block_idx;
    }

    secure_zero(final_buf, sizeof(final_buf));
    secure_zero(digest, sizeof(digest));
}

#elif defined(__aarch64__)

// Linux AT_HWCAP bits: HWCAP_ASIMD (1 << 1) | HWCAP_SHA2 (1 << 6).
constexpr uint64_t kHwcapSha2Required = (1ULL << 1) | (1ULL << 6);

#define BAF_SHA256_TARGET __attribute__((target("+sha2")))

BAF_SHA256_TARGET inline void sha256_round4_arm(uint32x4_t& s0, uint32x4_t& s1,
                                                uint32x4_t msg, const uint32_t* k) {
    const uint32x4_t wk = vaddq_u32(msg, vld1q_u32(k));
    const uint32x4_t t = s0;
    s0 = vsha256hq_u32(s0, s1, wk);
    s1 = vsha256h2q_u32(s1, t, wk);
}

BAF_SHA256_TARGET inline uint32x4_t sha256_sched_arm(uint32x4_t m0, uint32x4_t m1,
                                                     uint32x4_t m2, uint32x4_t m3) {
    return vsha256su1q_u32(vsha256su0q_u32(m0, m1), m2, m3);
}

BAF_SHA256_TARGET inline void sha256_compress_msg_arm(uint32x4_t& s0, uint32x4_t& s1,
                                                      uint32x4_t m0, uint32x4_t m1,
                                                      uint32x4_t m2, uint32x4_t m3) {
    const uint32x4_t abcd_save = s0;
    const uint32x4_t efgh_save = s1;

    sha256_round4_arm(s0, s1, m0, kSha256K + 0);
    m0 = sha256_sched_arm(m0, m1, m2, m3);
    sha256_round4_arm(s0, s1, m1, kSha256K + 4);
    m1 = sha256_sched_arm(m1, m2, m3, m0);
    sha256_round4_arm(s0, s1, m2, kSha256K + 8);
    m2 = sha256_sched_arm(m2, m3, m0, m1);
    sha256_round4_arm(s0, s1, m3, kSha256K + 12);
    m3 = sha256_sched_arm(m3, m0, m1, m2);

    sha256_round4_arm(s0, s1, m0, kSha256K + 16);
    m0 = sha256_sched_arm(m0, m1, m2, m3);
    sha256_round4_arm(s0, s1, m1, kSha256K + 20);
    m1 = sha256_sched_arm(m1, m2, m3, m0);
    sha256_round4_arm(s0, s1, m2, kSha256K + 24);
    m2 = sha256_sched_arm(m2, m3, m0, m1);
    sha256_round4_arm(s0, s1, m3, kSha256K + 28);
    m3 = sha256_sched_arm(m3, m0, m1, m2);

    sha256_round4_arm(s0, s1, m0, kSha256K + 32);
    m0 = sha256_sched_arm(m0, m1, m2, m3);
    sha256_round4_arm(s0, s1, m1, kSha256K + 36);
    m1 = sha256_sched_arm(m1, m2, m3, m0);
    sha256_round4_arm(s0, s1, m2, kSha256K + 40);
    m2 = sha256_sched_arm(m2, m3, m0, m1);
    sha256_round4_arm(s0, s1, m3, kSha256K + 44);
    m3 = sha256_sched_arm(m3, m0, m1, m2);

    sha256_round4_arm(s0, s1, m0, kSha256K + 48);
    sha256_round4_arm(s0, s1, m1, kSha256K + 52);
    sha256_round4_arm(s0, s1, m2, kSha256K + 56);
    sha256_round4_arm(s0, s1, m3, kSha256K + 60);

    s0 = vaddq_u32(s0, abcd_save);
    s1 = vaddq_u32(s1, efgh_save);
}

BAF_SHA256_TARGET inline uint32x4_t load_be32x4_arm(const uint8_t* ptr) {
    return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ptr)));
}

BAF_SHA256_TARGET inline void store_be32x4_arm(uint8_t* ptr, uint32x4_t v) {
    vst1q_u8(ptr, vrev32q_u8(vreinterpretq_u8_u32(v)));
}

BAF_SHA256_TARGET inline void sha256_compress_bytes_arm(uint32x4_t& s0, uint32x4_t& s1,
                                                        const uint8_t* block) {
    const uint32x4_t m0 = load_be32x4_arm(block + 0);
    const uint32x4_t m1 = load_be32x4_arm(block + 16);
    const uint32x4_t m2 = load_be32x4_arm(block + 32);
    const uint32x4_t m3 = load_be32x4_arm(block + 48);
    sha256_compress_msg_arm(s0, s1, m0, m1, m2, m3);
}

BAF_SHA256_TARGET void sha256_blocks_hw(uint32_t* state, const uint8_t* data, int64_t num_blocks) {
    uint32x4_t s0 = vld1q_u32(state);
    uint32x4_t s1 = vld1q_u32(state + 4);
    for (int64_t i = 0; i < num_blocks; ++i) {
        sha256_compress_bytes_arm(s0, s1, data);
        data += 64;
    }
    vst1q_u32(state, s0);
    vst1q_u32(state + 4, s1);
}

BAF_SHA256_TARGET void sha256_hash_to_bytes_arm(const uint8_t* data, int64_t len, uint8_t out[32]) {
    uint32x4_t s0 = vld1q_u32(kSha256Init);
    uint32x4_t s1 = vld1q_u32(kSha256Init + 4);
    int64_t pos = 0;
    while (len - pos >= 64) {
        sha256_compress_bytes_arm(s0, s1, data + pos);
        pos += 64;
    }
    uint8_t tail[128] = {};
    const int64_t rem = len - pos;
    if (rem > 0) {
        copy_bytes(tail, data + pos, rem);
    }
    tail[rem] = 0x80;
    const uint64_t bits = static_cast<uint64_t>(len) << 3;
    if (rem >= 56) {
        put_be64(tail + 120, bits);
        sha256_compress_bytes_arm(s0, s1, tail);
        sha256_compress_bytes_arm(s0, s1, tail + 64);
    } else {
        put_be64(tail + 56, bits);
        sha256_compress_bytes_arm(s0, s1, tail);
    }
    store_be32x4_arm(out, s0);
    store_be32x4_arm(out + 16, s1);
    secure_zero(tail, sizeof(tail));
}

BAF_SHA256_TARGET void sha256_pbkdf2_hw(const uint8_t* password, int64_t password_len,
                                        const uint8_t* salt, int64_t salt_len,
                                        int64_t iterations,
                                        uint8_t* out, int64_t out_len) {
    const uint32x4_t init_s0 = vld1q_u32(kSha256Init);
    const uint32x4_t init_s1 = vld1q_u32(kSha256Init + 4);

    uint8_t key_block[64] = {};
    if (password_len > 64) {
        sha256_hash_to_bytes_arm(password, password_len, key_block);
    } else if (password_len > 0) {
        copy_bytes(key_block, password, password_len);
    }

    uint8_t pad[64];
    for (int i = 0; i < 64; ++i) {
        pad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36u);
    }
    uint32x4_t inner_s0 = init_s0;
    uint32x4_t inner_s1 = init_s1;
    sha256_compress_bytes_arm(inner_s0, inner_s1, pad);

    for (int i = 0; i < 64; ++i) {
        pad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5cu);
    }
    uint32x4_t outer_s0 = init_s0;
    uint32x4_t outer_s1 = init_s1;
    sha256_compress_bytes_arm(outer_s0, outer_s1, pad);

    secure_zero(key_block, sizeof(key_block));
    secure_zero(pad, sizeof(pad));

    uint32x4_t salt_s0 = inner_s0;
    uint32x4_t salt_s1 = inner_s1;
    int64_t salt_pos = 0;
    while (salt_len - salt_pos >= 64) {
        sha256_compress_bytes_arm(salt_s0, salt_s1, salt + salt_pos);
        salt_pos += 64;
    }
    const int64_t salt_rem = salt_len - salt_pos;
    const uint64_t first_bits = (64ULL + static_cast<uint64_t>(salt_len) + 4ULL) << 3;

    static constexpr uint32_t kPad2[4] = {0x80000000u, 0, 0, 0};
    static constexpr uint32_t kPad3[4] = {0, 0, 0, 768u};
    const uint32x4_t pad2 = vld1q_u32(kPad2);
    const uint32x4_t pad3 = vld1q_u32(kPad3);

    uint8_t final_buf[128];
    uint8_t digest[32];
    int64_t out_pos = 0;
    uint32_t block_idx = 1;

    while (out_pos < out_len) {
        zero_bytes(final_buf, sizeof(final_buf));
        if (salt_rem > 0) {
            copy_bytes(final_buf, salt + salt_pos, salt_rem);
        }
        put_be32(final_buf + salt_rem, block_idx);
        final_buf[salt_rem + 4] = 0x80;

        uint32x4_t s0 = salt_s0;
        uint32x4_t s1 = salt_s1;
        if (salt_rem >= 52) {
            put_be64(final_buf + 120, first_bits);
            sha256_compress_bytes_arm(s0, s1, final_buf);
            sha256_compress_bytes_arm(s0, s1, final_buf + 64);
        } else {
            put_be64(final_buf + 56, first_bits);
            sha256_compress_bytes_arm(s0, s1, final_buf);
        }

        uint32x4_t m0 = s0;
        uint32x4_t m1 = s1;
        s0 = outer_s0;
        s1 = outer_s1;
        sha256_compress_msg_arm(s0, s1, m0, m1, pad2, pad3);

        uint32x4_t u0 = s0;
        uint32x4_t u1 = s1;
        uint32x4_t acc0 = u0;
        uint32x4_t acc1 = u1;

        for (int64_t iter = 1; iter < iterations; ++iter) {
            s0 = inner_s0;
            s1 = inner_s1;
            sha256_compress_msg_arm(s0, s1, u0, u1, pad2, pad3);
            m0 = s0;
            m1 = s1;

            s0 = outer_s0;
            s1 = outer_s1;
            sha256_compress_msg_arm(s0, s1, m0, m1, pad2, pad3);
            u0 = s0;
            u1 = s1;

            acc0 = veorq_u32(acc0, u0);
            acc1 = veorq_u32(acc1, u1);
        }

        store_be32x4_arm(digest, acc0);
        store_be32x4_arm(digest + 16, acc1);
        int64_t chunk = out_len - out_pos;
        if (chunk > 32) {
            chunk = 32;
        }
        copy_bytes(out + out_pos, digest, chunk);
        out_pos += chunk;
        ++block_idx;
    }

    secure_zero(final_buf, sizeof(final_buf));
    secure_zero(digest, sizeof(digest));
}

#endif

} // namespace

extern "C" bool baf_crypto_has_sha256(void) {
#if defined(__x86_64__)
    int32_t s = __atomic_load_n(&g_sha256_state, __ATOMIC_RELAXED);
    if (s == 0) {
        s = probe_sha256() ? 2 : 1;
        __atomic_store_n(&g_sha256_state, s, __ATOMIC_RELAXED);
    }
    return s == 2;
#elif defined(__aarch64__)
    return (baf_auxv_hwcap & kHwcapSha2Required) == kHwcapSha2Required;
#endif
}

extern "C" void baf_crypto_sha256_blocks(uint32_t* state, const uint8_t* data, int64_t num_blocks) {
    if (num_blocks <= 0) {
        return;
    }
    sha256_blocks_hw(state, data, num_blocks);
}

extern "C" void baf_crypto_sha256_pbkdf2(const uint8_t* password, int64_t password_len,
                                         const uint8_t* salt, int64_t salt_len,
                                         int64_t iterations,
                                         uint8_t* out, int64_t out_len) {
    if (iterations < 1 || out_len <= 0) {
        return;
    }
    sha256_pbkdf2_hw(password, password_len, salt, salt_len, iterations, out, out_len);
}

#else

extern "C" bool baf_crypto_has_sha256(void) {
    return false;
}

extern "C" void baf_crypto_sha256_blocks(uint32_t*, const uint8_t*, int64_t) {}
extern "C" void baf_crypto_sha256_pbkdf2(const uint8_t*, int64_t, const uint8_t*, int64_t,
                                         int64_t, uint8_t*, int64_t) {}

#endif
