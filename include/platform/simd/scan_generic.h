/*
 *     Copyright 2026-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */
#pragma once

#include <gsl/gsl-lite.hpp>

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

/**
 * The generic backend relies on the GCC/Clang vector extensions, which are
 * not available with MSVC.
 */
#if defined(__GNUC__) || defined(__clang__)
#define CB_SIMD_HAVE_GENERIC_BACKEND 1
#else
#define CB_SIMD_HAVE_GENERIC_BACKEND 0
#endif

#if CB_SIMD_HAVE_GENERIC_BACKEND

/**
 * Architecture independent implementation of the cb::simd scan functions.
 *
 * It is used on platforms without a dedicated backend (e.g. s390x), and
 * the unit tests run it on all platforms so that it gets CV coverage even
 * though we don't have CV for all of the platforms using it.
 */
namespace cb::simd::generic {

namespace detail {

/**
 * A 128-bit vector of 16 unsigned bytes.
 *
 * We use the GCC/Clang generic vector extensions rather than the platform
 * specific intrinsics. When the target supports SIMD instructions (e.g.
 * SSE2, NEON or the s390x Vector Extension Facility) the compiler emits
 * them, otherwise it falls back to scalar code.
 */
using simd_vector_t = unsigned char __attribute__((vector_size(16)));

/**
 * Load some data into a vector.
 */
inline simd_vector_t load_128bit(gsl::span<const unsigned char> data) {
#if CB_DEVELOPMENT_ASSERTS
    Expects(data.size() >= 16);
#endif
    simd_vector_t ret;
    std::memcpy(&ret, data.data(), sizeof(ret));
    return ret;
}

/**
 * Create a vector with all elements set to the provided value.
 */
template <char Value>
inline simd_vector_t splat_128bit() {
    // Scalar operands are broadcast to all elements of the vector
    return simd_vector_t{} + static_cast<unsigned char>(Value);
}

/**
 * Set all bits of any matching elements to 1.
 */
template <char... Chars>
inline simd_vector_t eq_any_of_128bit(simd_vector_t bytes) {
    // The comparison returns a vector of signed char
    return std::bit_cast<simd_vector_t>(
            (... | (bytes == splat_128bit<Chars>())));
}

/**
 * Performs a bitwise OR between the elements of the two vectors.
 */
inline simd_vector_t or_128bit(simd_vector_t x, simd_vector_t y) {
    return x | y;
}

/**
 * Compares the elements with the value of LessThan (unsigned comparison,
 * same as the NEON implementation).
 */
template <char LessThan>
inline simd_vector_t lt_128bit(simd_vector_t bytes) {
    return std::bit_cast<simd_vector_t>(bytes < splat_128bit<LessThan>());
}

/**
 * Count the number of elements until the first match in the result of a logical
 * operation (after eq_any_of_128bit).
 * @return the number of elements until the match or the number of elements in
 * the vector if nothing matches.
 */
inline int scan_matches(simd_vector_t rv) {
    static_assert(std::endian::native == std::endian::little ||
                          std::endian::native == std::endian::big,
                  "scan_matches does not support mixed endian");
    std::array<uint64_t, 2> words{};
    std::memcpy(words.data(), &rv, sizeof(words));
    // Each matching element is 0xff and the others are 0x00. The first
    // element in memory is the least significant byte of the first word
    // on little endian and the most significant byte on big endian. The
    // number of zero bits before the first match divided by 8 is then the
    // number of non-matching elements (std::countX_zero(0) returns 64).
    const auto count = [](uint64_t word) {
        if constexpr (std::endian::native == std::endian::little) {
            return std::countr_zero(word);
        } else {
            return std::countl_zero(word);
        }
    };
    if (words[0] != 0) {
        return count(words[0]) / 8;
    }
    return 8 + (count(words[1]) / 8);
}

} // namespace detail

/**
 * Generic implementation of cb::simd::scan_any_of_128bit.
 */
template <char... Chars>
inline int scan_any_of_128bit(gsl::span<const unsigned char> data) {
    static_assert(sizeof...(Chars) != 0);
    auto bytes = detail::load_128bit(data);
    auto rv = detail::eq_any_of_128bit<Chars...>(bytes);
    return detail::scan_matches(rv);
}

/**
 * Generic implementation of cb::simd::scan_lt_or_any_of_128bit.
 */
template <char LessThan, char... OrChars>
inline int scan_lt_or_any_of_128bit(gsl::span<const unsigned char> data) {
    static_assert(sizeof...(OrChars) != 0);
    auto bytes = detail::load_128bit(data);
    auto rv = detail::eq_any_of_128bit<OrChars...>(bytes);
    rv = detail::or_128bit(rv, detail::lt_128bit<LessThan>(bytes));
    return detail::scan_matches(rv);
}

} // namespace cb::simd::generic

#endif // CB_SIMD_HAVE_GENERIC_BACKEND
