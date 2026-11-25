/*
 *     Copyright 2024-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#pragma once

#include <gsl/gsl-lite.hpp>
#include <platform/cacheline_aligned.h>
#include <platform/corestore.h>
#include <relaxed_atomic.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace cb {

/**
 * Enumeration used as the default Index template parameter of Unshared<Index,
 * Count, Integer>. Allows only a single value to be stored.
 */
enum class MonoIndex : std::size_t {
    Default = 0,
    Count = 1,
};

/**
 * A high-performance counter (or set of counters) optimised to reduce
 * cross-cache communication.
 *
 * The counters can be read in two modes:
 * - estimate (off by up to NUM_CPUS x threshold)
 * - precise (which updates the estimate as a side effect)
 *
 * Every update to these counters is stored as a delta in a core-local counter.
 * Whenever the core-local delta goes above the configured threshold, the delta
 * is cleared and the estiamte is updated with it.
 *
 * The precise read works by clearing all of the deltas, and updating the
 * estimate. Since clearing the deltas is not a single atomic operation, the
 * precise value is still not a point-in-time snapshot. The cleared deltas are
 * applied to the estimate once at the end of the read (rather than once per
 * core) so a concurrent estimate read may briefly observe a value lower than
 * it would otherwise; the difference is within the documented drift of
 * NUM_CPUS x threshold.
 *
 * Additionally, an interleaved sequence of Decrement(Core-1), GetPrecise,
 * Increment(Core-2) could leave the internal estimate negative.
 *
 * To fix this, any negative values are capped to 0 when they are returned to
 * the caller and the caller will never observe the negative values.
 *
 * @tparam Index an enumeration type which can be used to read the stored value.
 * If this type has a Default member, that will be used as a default parameter
 * to some methods.
 * @tparam Count the number of values that should be stored. If the enumeration
 * has a Count enumerator, it's integer value is used as the count.
 * @tparam Integer the signed integer type to use for the counters.
 * @tparam CountFn passed down to CoreStore.
 * @tparam IndexFn passed down to CoreStore.
 */
template <typename Index,
          std::size_t Count = std::size_t(Index::Count),
          typename Integer = std::int64_t,
          CountFnType CountFn = cb::get_cpu_count,
          IndexFnType IndexFn = cb::stripe_for_current_cpu>
struct Unshared {
public:
    static_assert(std::is_enum_v<Index>, "Index must be an enumeration");
    static_assert(Count, "Count must be greater than 0");
    static_assert(std::is_signed_v<Integer>,
                  "Integer must be a signed integer type");

    /**
     * Set the threshold for the maximum core-local delta that is allowed,
     * before we have to update the estimate.
     */
    void setCoreThreshold(Integer value) {
        coreThreshold = value;
    }

    /**
     * Get the threshold for the maximum core-local delta.
     */
    Integer getCoreThreshold() const {
        return coreThreshold;
    }

    /**
     * Returns the maximum difference that can be observed between an estimate
     * read and a precise read.
     */
    Integer getMaximumDrift() const {
        return coreThreshold * static_cast<Integer>(CountFn());
    }

    /**
     * Performs arithmetic addition on the counter.
     * This may update the estiamte, if it causes the core-local delta to go
     * above the allowed threshold.
     */
    void add(Integer value, Index index = Index::Default) {
        const auto i = static_cast<std::size_t>(index);
        auto& delta = (*coreDeltas.get())[i];
        auto newDelta = delta.fetch_add(value) + value;

        // Check if we need to update the estimates.
        if (std::abs(newDelta) > coreThreshold) {
            auto clearedDelta = delta.exchange(0);
            estimates->values[i].fetch_add(clearedDelta);
            if constexpr (Count > 1) {
                estimates->sum.fetch_add(clearedDelta);
            }
        }
    }

    /**
     * Performs arithmetic subtraction on the counter.
     * This may update the estiamte, if it causes the core-local delta to go
     * above the allowed threshold.
     */
    void sub(Integer value, Index index = Index::Default) {
        return add(-value, index);
    }

    /**
     * Reads the current estimate for the element at the given index.
     * If Index=MonoIndex, this function can be called without parameters.
     * NOTE: If the Index type is MonoIndex, this function can be called without
     * parameters.
     * @return the current estimate
     */
    Integer getEstimate(Index index = Index::Default) const {
        return std::max(
                Integer{},
                estimates->values[static_cast<std::size_t>(index)].load());
    }

    /**
     * Updates the estimate for the element at the given index, by clearing all
     * CoreLocal deltas, and returns the new estimate.
     * NOTE: If the Index type is MonoIndex, this function can be called without
     * parameters.
     * @return the current estimate
     */
    Integer getPrecise(Index index = Index::Default) const {
        const auto i = static_cast<std::size_t>(index);
        Integer cleared{};
        for (auto& core : coreDeltas) {
            cleared += clearDelta((*core.get())[i]);
        }
        addToEstimateSum(cleared);
        return std::max(Integer{}, addToEstimate(i, cleared));
    }

    /**
     * Returns the sum of the current estimates, using a single atomic load
     * instruction.
     * @return the current estimate
     */
    Integer getEstimateSum() const {
        if constexpr (Count > 1) {
            return std::max(Integer{}, estimates->sum.load());
        }
        return std::max(Integer{}, estimates->values[0].load());
    }

    /**
     * Updates the estimates of all elements, by clearing the core-local deltas,
     * and returns the sum of all estimates after the update. Each core's
     * cache line is visited once for all elements.
     * @return the sum of the updated estimates
     */
    Integer getPreciseSum() const {
        std::array<Integer, Count> cleared{};
        for (auto& core : coreDeltas) {
            auto& deltas = *core.get();
            for (std::size_t i = 0; i < Count; i++) {
                cleared[i] += clearDelta(deltas[i]);
            }
        }
        Integer sum{};
        Integer totalCleared{};
        for (std::size_t i = 0; i < Count; i++) {
            sum += std::max(Integer{}, addToEstimate(i, cleared[i]));
            totalCleared += cleared[i];
        }
        addToEstimateSum(totalCleared);
        return std::max(Integer{}, sum);
    }

    /**
     * Zeroes everything, except the threshold.
     */
    void reset() {
        for (auto& core : coreDeltas) {
            auto& deltas = *core.get();
            std::fill(deltas.begin(), deltas.end(), Integer{});
        }
        std::fill(
                estimates->values.begin(), estimates->values.end(), Integer{});
        estimates->sum.reset();
    }

private:
    /**
     * Storage for the require number of counters.
     */
    using Array = std::array<cb::RelaxedAtomic<Integer>, Count>;

    /**
     * Clear a single core-local delta. Idle cores (delta of zero) are only
     * read, not written, so their cache line is not taken from them.
     * @param delta the core-local delta to clear
     * @return the value cleared
     */
    static Integer clearDelta(cb::RelaxedAtomic<Integer>& delta) {
        if (delta.load() == 0) {
            return Integer{};
        }
        return delta.exchange(0);
    }

    /**
     * Add the given cleared delta to the estimate for an element. The caller
     * must also add it to the sum of estimates (see addToEstimateSum).
     * @param i the element to update
     * @param cleared the total of the deltas cleared for the element
     * @return the updated estimate
     */
    Integer addToEstimate(std::size_t i, Integer cleared) const {
        if (cleared == 0) {
            return estimates->values[i].load();
        }
        return estimates->values[i].fetch_add(cleared) + cleared;
    }

    /**
     * Add the given cleared deltas to the sum of estimates, which is only
     * maintained when there is more than one counter.
     * @param cleared the total of the deltas cleared for all elements
     */
    void addToEstimateSum(Integer cleared) const {
        if constexpr (Count > 1) {
            if (cleared != 0) {
                estimates->sum.fetch_add(cleared);
            }
        }
    }

    /**
     * The core-local deltas of all counters, each core's on its own cache
     * line.
     * Marked mutable so we can getPrecise on a const object while also updating
     * the estimates.
     */
    mutable CoreStore<CachelineAligned<Array>, CountFn, IndexFn> coreDeltas{};
    /**
     * The threshold for the core-local deltas for all counters.
     * Read (with coreDeltas) on every add, so kept apart from the estimates.
     */
    cb::RelaxedAtomic<Integer> coreThreshold{};
    /**
     * The values written when a delta is flushed or a precise read is made.
     */
    struct Estimates {
        /**
         * The current estimates of all counters.
         */
        Array values{};
        /**
         * The sum of all estimates.
         * NOTE: This member is unused when the number of counters is 1.
         */
        cb::RelaxedAtomic<Integer> sum{};
    };
    /**
     * The estimates, mutable for the reason given above.
     * They are written by every core, so they are on their own cache line to
     * avoid invalidating the read-mostly members above in other cores' caches.
     */
    mutable CachelineAligned<Estimates> estimates{};
};

/**
 * A variant of Unshared with only a single value.
 */
template <typename Integer = std::int64_t>
using MonoUnshared = Unshared<MonoIndex, 1, Integer>;

} // namespace cb
