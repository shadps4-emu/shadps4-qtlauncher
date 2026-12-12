// SPDX-FileCopyrightText: Copyright 2026 shadLauncher4 Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cstring>

#include "common/sha256.h"

#if defined(__x86_64__) || defined(_M_X64)
#define SHA256_X86_SHANI 1
#include <immintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace Common {

namespace {

alignas(16) constexpr u32 K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

void CompressPortable(u32* state, const u8* data, size_t num_blocks) {
    for (; num_blocks > 0; --num_blocks, data += 64) {
        u32 w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (u32{data[i * 4]} << 24) | (u32{data[i * 4 + 1]} << 16) |
                   (u32{data[i * 4 + 2]} << 8) | u32{data[i * 4 + 3]};
        }
        for (int i = 16; i < 64; ++i) {
            const u32 s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const u32 s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        u32 a = state[0], b = state[1], c = state[2], d = state[3];
        u32 e = state[4], f = state[5], g = state[6], h = state[7];
        for (int i = 0; i < 64; ++i) {
            const u32 s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const u32 t1 = h + s1 + ((e & f) ^ (~e & g)) + K[i] + w[i];
            const u32 s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const u32 t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
}

#ifdef SHA256_X86_SHANI

#if defined(__GNUC__) || defined(__clang__)
#define SHANI_TARGET __attribute__((target("sha,sse4.1,ssse3")))
#else
#define SHANI_TARGET
#endif

SHANI_TARGET void CompressShaNi(u32* state, const u8* data, size_t num_blocks) {
    const __m128i byteswap = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);

    // Rearrange the state words into the ABEF / CDGH layout the instructions expect.
    __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[0]));
    __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[4]));
    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    state1 = _mm_shuffle_epi32(state1, 0x1B);
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);

    for (; num_blocks > 0; --num_blocks, data += 64) {
        const __m128i saved0 = state0;
        const __m128i saved1 = state1;

        __m128i w[4];
        for (int i = 0; i < 4; ++i) {
            w[i] = _mm_shuffle_epi8(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i * 16)), byteswap);
        }

        // Each iteration performs four rounds.
        for (int i = 0; i < 16; ++i) {
            if (i >= 4) {
                // Message schedule for the next four words.
                __m128i next = _mm_sha256msg1_epu32(w[i & 3], w[(i + 1) & 3]);
                next = _mm_add_epi32(next, _mm_alignr_epi8(w[(i + 3) & 3], w[(i + 2) & 3], 4));
                w[i & 3] = _mm_sha256msg2_epu32(next, w[(i + 3) & 3]);
            }
            __m128i msg = _mm_add_epi32(
                w[i & 3], _mm_load_si128(reinterpret_cast<const __m128i*>(&K[i * 4])));
            state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
            msg = _mm_shuffle_epi32(msg, 0x0E);
            state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
        }

        state0 = _mm_add_epi32(state0, saved0);
        state1 = _mm_add_epi32(state1, saved1);
    }

    tmp = _mm_shuffle_epi32(state0, 0x1B);
    state1 = _mm_shuffle_epi32(state1, 0xB1);
    state0 = _mm_blend_epi16(tmp, state1, 0xF0);
    state1 = _mm_alignr_epi8(state1, tmp, 8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[0]), state0);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[4]), state1);
}

bool CpuHasShaNi() {
    u32 leaf1_ecx = 0;
    u32 leaf7_ebx = 0;
#ifdef _MSC_VER
    int regs[4];
    __cpuid(regs, 0);
    if (regs[0] < 7) {
        return false;
    }
    __cpuid(regs, 1);
    leaf1_ecx = static_cast<u32>(regs[2]);
    __cpuidex(regs, 7, 0);
    leaf7_ebx = static_cast<u32>(regs[1]);
#else
    unsigned int eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        return false;
    }
    leaf1_ecx = ecx;
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        return false;
    }
    leaf7_ebx = ebx;
#endif
    const bool ssse3 = (leaf1_ecx & (1u << 9)) != 0;
    const bool sse41 = (leaf1_ecx & (1u << 19)) != 0;
    const bool sha = (leaf7_ebx & (1u << 29)) != 0;
    return ssse3 && sse41 && sha;
}

#endif // SHA256_X86_SHANI

} // namespace

Sha256::Sha256()
    : compress(CompressPortable), state{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19} {
#ifdef SHA256_X86_SHANI
    static const bool has_sha_ni = CpuHasShaNi();
    if (has_sha_ni) {
        compress = CompressShaNi;
    }
#endif
}

void Sha256::Update(const void* data, size_t length) {
    const u8* input = static_cast<const u8*>(data);
    total_bytes += length;

    if (buffered > 0) {
        const size_t take = std::min(length, buffer.size() - buffered);
        std::memcpy(buffer.data() + buffered, input, take);
        buffered += take;
        input += take;
        length -= take;
        if (buffered < buffer.size()) {
            return;
        }
        compress(state.data(), buffer.data(), 1);
        buffered = 0;
    }

    if (const size_t num_blocks = length / 64; num_blocks > 0) {
        compress(state.data(), input, num_blocks);
        input += num_blocks * 64;
        length -= num_blocks * 64;
    }

    if (length > 0) {
        std::memcpy(buffer.data(), input, length);
        buffered = length;
    }
}

Sha256::Digest Sha256::Finish() {
    const u64 total_bits = total_bytes * 8;

    u8 padding[72] = {0x80};
    // Pad up to 56 mod 64, then append the 64-bit big-endian message length.
    const size_t pad_length = (buffered < 56 ? 56 : 120) - buffered;
    for (int i = 0; i < 8; ++i) {
        padding[pad_length + i] = static_cast<u8>(total_bits >> (56 - i * 8));
    }
    Update(padding, pad_length + 8);

    Digest digest;
    for (size_t i = 0; i < state.size(); ++i) {
        digest[i * 4] = static_cast<u8>(state[i] >> 24);
        digest[i * 4 + 1] = static_cast<u8>(state[i] >> 16);
        digest[i * 4 + 2] = static_cast<u8>(state[i] >> 8);
        digest[i * 4 + 3] = static_cast<u8>(state[i]);
    }
    return digest;
}

} // namespace Common
