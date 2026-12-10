/*
 *     Copyright 2021-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#pragma once
#include <unistd.h>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace cb::cgroup {
class ControlGroup;
namespace priv {
// Allow the root of the filesystem to be passed in to allow for unit
// tests
std::unique_ptr<ControlGroup> make_control_group(std::string root = "",
                                                 pid_t pid = getpid());

void setTraceCallback(std::function<void(std::string_view)> cb);

/**
 * Check whether a filesystem path exists without throwing on permission or
 * filesystem errors.
 *
 * @param path The path to check
 * @return true if the path exists and no error occurred
 */
bool file_exists(const std::filesystem::path& path) noexcept;

/**
 * Convert CPU ticks in USER_HZ units to microseconds without losing
 * precision when USER_HZ does not evenly divide 1000.
 *
 * @param ticks The tick count read from cgroup accounting files
 * @param user_hz The system clock ticks per second (sysconf(_SC_CLK_TCK))
 * @return The duration in microseconds
 */
std::chrono::microseconds ticks_to_microseconds(uint64_t ticks, long user_hz);

/**
 * Calculate available CPU percentage (100 per full core) from cgroup quota
 * and period values using overflow-safe integer arithmetic.
 *
 * @param quota The CPU quota in microseconds
 * @param period The CPU period in microseconds
 * @return The available CPU percentage, or 0 if period is 0
 */
size_t calculate_cpu_quota_percent(uint64_t quota, uint64_t period);
} // namespace priv
} // namespace cb::cgroup
