/*
 *     Copyright 2023-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include <folly/portability/GTest.h>

#include <platform/simd/scan.h>
#include <platform/simd/scan_generic.h>

#include <string>
#include <type_traits>

static gsl::span<const unsigned char> testString = {
        reinterpret_cast<const unsigned char*>("0123456789ABCDEF"), 16};

static gsl::span<const unsigned char> testStringReversed = {
        reinterpret_cast<const unsigned char*>("FEDCBA9876543210"), 16};

/**
 * Backend using the cb::simd functions as selected for the platform.
 */
struct NativeBackend {
    template <char... Chars>
    static int scan_any_of(gsl::span<const unsigned char> data) {
        return cb::simd::scan_any_of_128bit<Chars...>(data);
    }
    template <char LessThan, char... OrChars>
    static int scan_lt_or_any_of(gsl::span<const unsigned char> data) {
        return cb::simd::scan_lt_or_any_of_128bit<LessThan, OrChars...>(data);
    }
};

#if CB_SIMD_HAVE_GENERIC_BACKEND
/**
 * Backend using the architecture independent implementation, which is
 * tested on all platforms as it is used on platforms we don't have CV for.
 */
struct GenericBackend {
    template <char... Chars>
    static int scan_any_of(gsl::span<const unsigned char> data) {
        return cb::simd::generic::scan_any_of_128bit<Chars...>(data);
    }
    template <char LessThan, char... OrChars>
    static int scan_lt_or_any_of(gsl::span<const unsigned char> data) {
        return cb::simd::generic::scan_lt_or_any_of_128bit<LessThan,
                                                           OrChars...>(data);
    }
};
using Backends = ::testing::Types<NativeBackend, GenericBackend>;
#else
using Backends = ::testing::Types<NativeBackend>;
#endif

/**
 * Generate readable test names (Native / Generic) for the typed tests.
 */
struct BackendName {
    template <typename T>
    static std::string GetName(int) {
        if constexpr (std::is_same_v<T, NativeBackend>) {
            return "Native";
        } else {
            return "Generic";
        }
    }
};

template <typename Backend>
class SimdScanTest : public ::testing::Test {};

TYPED_TEST_SUITE(SimdScanTest, Backends, BackendName);

TYPED_TEST(SimdScanTest, ScanAnyOfSingleMatch) {
    EXPECT_EQ(0, TypeParam::template scan_any_of<'0'>(testString));
    EXPECT_EQ(1, TypeParam::template scan_any_of<'1'>(testString));
    EXPECT_EQ(2, TypeParam::template scan_any_of<'2'>(testString));
    EXPECT_EQ(3, TypeParam::template scan_any_of<'3'>(testString));
    EXPECT_EQ(4, TypeParam::template scan_any_of<'4'>(testString));
    EXPECT_EQ(5, TypeParam::template scan_any_of<'5'>(testString));
    EXPECT_EQ(6, TypeParam::template scan_any_of<'6'>(testString));
    EXPECT_EQ(7, TypeParam::template scan_any_of<'7'>(testString));
    EXPECT_EQ(8, TypeParam::template scan_any_of<'8'>(testString));
    EXPECT_EQ(9, TypeParam::template scan_any_of<'9'>(testString));
    EXPECT_EQ(10, TypeParam::template scan_any_of<'A'>(testString));
    EXPECT_EQ(11, TypeParam::template scan_any_of<'B'>(testString));
    EXPECT_EQ(12, TypeParam::template scan_any_of<'C'>(testString));
    EXPECT_EQ(13, TypeParam::template scan_any_of<'D'>(testString));
    EXPECT_EQ(14, TypeParam::template scan_any_of<'E'>(testString));
    EXPECT_EQ(15, TypeParam::template scan_any_of<'F'>(testString));
    // Missing bytes return 16.
    EXPECT_EQ(16, TypeParam::template scan_any_of<'?'>(testString));
}

TYPED_TEST(SimdScanTest, ScanAnyOfMultipleMatches) {
    EXPECT_EQ(1, (TypeParam::template scan_any_of<'1', '2'>(testString)));
    EXPECT_EQ(1, (TypeParam::template scan_any_of<'2', '1'>(testString)));
    EXPECT_EQ(
            1,
            (TypeParam::template scan_any_of<'1', '2', '3', '4'>(testString)));
    EXPECT_EQ(16, (TypeParam::template scan_any_of<'?', '!'>(testString)));
}

TYPED_TEST(SimdScanTest, ScanLtOrAnyOfSingleMatch) {
    EXPECT_EQ(0,
              (TypeParam::template scan_lt_or_any_of<'\0', '0'>(testString)));
    EXPECT_EQ(1,
              (TypeParam::template scan_lt_or_any_of<'\0', '1'>(testString)));

    EXPECT_EQ(3, (TypeParam::template scan_lt_or_any_of<'0', '3'>(testString)));
    EXPECT_EQ(3, (TypeParam::template scan_lt_or_any_of<'0', '3'>(testString)));

    EXPECT_EQ(0, (TypeParam::template scan_lt_or_any_of<'1', '3'>(testString)));
    EXPECT_EQ(0, (TypeParam::template scan_lt_or_any_of<'1', '3'>(testString)));

    EXPECT_EQ(0, (TypeParam::template scan_lt_or_any_of<'5', '3'>(testString)));
    EXPECT_EQ(0, (TypeParam::template scan_lt_or_any_of<'5', '3'>(testString)));

    EXPECT_EQ(15,
              (TypeParam::template scan_lt_or_any_of<'\0', '0'>(
                      testStringReversed)));
    EXPECT_EQ(14,
              (TypeParam::template scan_lt_or_any_of<'\0', '1'>(
                      testStringReversed)));

    // First character less than 'A' is 9, which is the 7th character (after
    // A-F).
    EXPECT_EQ(6,
              (TypeParam::template scan_lt_or_any_of<'A', '3'>(
                      testStringReversed)));
}
