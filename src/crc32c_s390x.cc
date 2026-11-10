/*
 *     Copyright 2026-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

/**
 * CRC-32C for s390x using the z/Architecture Vector Extension Facility
 * (built for z14 and newer).
 *
 * The input is processed in 16 byte blocks treated as polynomials over
 * GF(2). Blocks are "folded" forward with carry-less multiplication
 * (VECTOR GALOIS FIELD MULTIPLY SUM AND ACCUMULATE, available as
 * vec_gfmsum_accum_128()) by constants of the form x^n mod P(x), which
 * keeps a 128 bit value congruent (mod P) to the data consumed so far.
 * The final 128 bit value is reduced by the table driven software
 * implementation.
 *
 * CRC-32C is bit-reflected: the least significant bit of the first byte
 * is the highest order coefficient. Loading 16 bytes and reversing the
 * byte order gives the little-endian 128 bit value of the block, where
 * bit (127 - j) holds the coefficient of x^j. In this representation
 * vector doubleword element 0 holds the low order half (x^0..x^63) and
 * element 1 holds the high order half (x^64..x^127) of the block.
 */

// This file is only added to the build on s390x (see CMakeLists.txt).
// Tools which process every source file in the tree (such as clang-tidy
// on other architectures) should see an empty translation unit rather
// than fail.
#if defined(__s390x__)

#if !defined(__VX__)
#error "crc32c_s390x.cc requires the Vector Extension Facility (-march=z14)"
#endif

#include <platform/crc32c.h>

#include <vecintrin.h>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace {

using VecU64 = __vector unsigned long long;
using VecU8 = __vector unsigned char;
using VecU32 = __vector unsigned int;

/** The CRC-32C (Castagnoli) polynomial, x^32 term implied. */
constexpr uint64_t CrcPolynomial = 0x1EDC6F41;

/** Size of a vector register in bytes. */
constexpr size_t BlockSize = 16;

/** Number of blocks folded in parallel by the main loop. */
constexpr size_t Lanes = 4;

/** Inputs shorter than this are handled by the software implementation. */
constexpr size_t MinimumLength = BlockSize * Lanes;

/**
 * Compute x^exponent mod P(x).
 *
 * @param exponent the power of x to reduce
 * @return the remainder in normal bit order (bit k is the coefficient of
 *         x^k)
 */
constexpr uint32_t xpowModP(unsigned int exponent) {
    uint64_t remainder = 1;
    for (unsigned int ii = 0; ii < exponent; ++ii) {
        remainder <<= 1;
        if ((remainder & (uint64_t{1} << 32)) != 0) {
            remainder ^= (uint64_t{1} << 32) | CrcPolynomial;
        }
    }
    return static_cast<uint32_t>(remainder);
}

/**
 * Compute the constant used to move a 64 bit block half forward by
 * `distance` bits.
 *
 * The constant is in the bit-reflected 64 bit form (bit 63 - j holds the
 * coefficient of x^j). Multiplying two values in this form yields their
 * product times x in the bit-reflected 128 bit form, which is compensated
 * for by using x^(distance - 1).
 *
 * @param distance the number of bits to move the data forward
 * @return the reflected fold constant
 */
constexpr uint64_t foldConstant(unsigned int distance) {
    const uint32_t remainder = xpowModP(distance - 1);
    uint64_t reflected = 0;
    for (unsigned int bit = 0; bit < 32; ++bit) {
        if ((remainder & (uint32_t{1} << bit)) != 0) {
            reflected |= uint64_t{1} << (63 - bit);
        }
    }
    return reflected;
}

/** Distance (in bits) the main loop moves each lane forward. */
constexpr unsigned int Fold4Distance = Lanes * BlockSize * 8;

/** Distance (in bits) to move a single block forward. */
constexpr unsigned int Fold1Distance = BlockSize * 8;

// Fold constants. The "Low" constant multiplies the low order half of a
// block (vector element 0) and the "High" constant the high order half
// (element 1), which is 64 bits further from the end of the message.
constexpr uint64_t Fold4Low = foldConstant(Fold4Distance);
constexpr uint64_t Fold4High = foldConstant(Fold4Distance + 64);
constexpr uint64_t Fold1Low = foldConstant(Fold1Distance);
constexpr uint64_t Fold1High = foldConstant(Fold1Distance + 64);

/** Permute mask reversing the order of all 16 bytes in a vector. */
constexpr VecU8 ByteReverseMask = {
        15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};

/**
 * Load a 16 byte block (no alignment requirement) in the bit-reflected
 * representation described at the top of the file.
 *
 * @param ptr the block to load
 * @return the reflected block
 */
inline VecU64 loadReflected(const uint8_t* ptr) {
    const VecU8 bytes = vec_xl(0, ptr);
    return std::bit_cast<VecU64>(vec_perm(bytes, bytes, ByteReverseMask));
}

/**
 * Store a value in the reflected representation back to its original
 * byte order (the inverse of loadReflected()).
 *
 * @param ptr where to store the 16 bytes
 * @param value the value to store
 */
inline void storeReflected(uint8_t* ptr, VecU64 value) {
    const auto bytes = std::bit_cast<VecU8>(value);
    vec_xst(vec_perm(bytes, bytes, ByteReverseMask), 0, ptr);
}

/**
 * Fold a block forward and add (xor) it to another block.
 *
 * @param value the block to move forward
 * @param constants the fold constants for the low and high order half
 * @param accumulator the block to add the result to
 * @return (value[0] * constants[0]) ^ (value[1] * constants[1]) ^
 *         accumulator
 */
inline VecU64 fold(VecU64 value, VecU64 constants, VecU64 accumulator) {
    return std::bit_cast<VecU64>(vec_gfmsum_accum_128(
            value, constants, std::bit_cast<VecU8>(accumulator)));
}

} // namespace

uint32_t crc32c_hw(const uint8_t* buf, size_t len, uint32_t crc_in) {
    if (len < MinimumLength) {
        return crc32c_sw(buf, len, crc_in);
    }

    const VecU64 fold4 = {Fold4Low, Fold4High};
    const VecU64 fold1 = {Fold1Low, Fold1High};

    // Seed the lanes with the first 64 bytes. The (pre-inverted) CRC
    // value is added to the first four bytes of the message, which live
    // in the rightmost word of the first block.
    const VecU64 initial = std::bit_cast<VecU64>(VecU32{0, 0, 0, ~crc_in});
    VecU64 lane0 = loadReflected(buf) ^ initial;
    VecU64 lane1 = loadReflected(buf + BlockSize);
    VecU64 lane2 = loadReflected(buf + 2 * BlockSize);
    VecU64 lane3 = loadReflected(buf + 3 * BlockSize);
    buf += MinimumLength;
    len -= MinimumLength;

    // Fold each lane forward by 512 bits and add the next block. Four
    // independent lanes hide the latency of the multiply.
    while (len >= MinimumLength) {
        lane0 = fold(lane0, fold4, loadReflected(buf));
        lane1 = fold(lane1, fold4, loadReflected(buf + BlockSize));
        lane2 = fold(lane2, fold4, loadReflected(buf + 2 * BlockSize));
        lane3 = fold(lane3, fold4, loadReflected(buf + 3 * BlockSize));
        buf += MinimumLength;
        len -= MinimumLength;
    }

    // Collapse the lanes into one, then fold in any remaining blocks.
    lane0 = fold(lane0, fold1, lane1);
    lane0 = fold(lane0, fold1, lane2);
    lane0 = fold(lane0, fold1, lane3);
    while (len >= BlockSize) {
        lane0 = fold(lane0, fold1, loadReflected(buf));
        buf += BlockSize;
        len -= BlockSize;
    }

    // lane0 is congruent to the message consumed so far (including the
    // initial CRC). Its CRC with a zero initial value (crc32c_sw inverts
    // crc_in, hence ~0) is the CRC of everything consumed so far; then
    // continue with the remaining tail.
    std::array<uint8_t, BlockSize> folded{};
    storeReflected(folded.data(), lane0);
    const auto crc = crc32c_sw(folded.data(), folded.size(), ~uint32_t{0});
    return crc32c_sw(buf, len, crc);
}

uint32_t crc32c_hw_1way(const uint8_t* buf, size_t len, uint32_t crc_in) {
    return crc32c_hw(buf, len, crc_in);
}

#endif // defined(__s390x__)
