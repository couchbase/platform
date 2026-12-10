/*
 *     Copyright 2021-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include "cgroup_private.h"
#include <cgroup/cgroup.h>
#include <fmt/format.h>
#include <platform/dirutils.h>
#include <platform/split_string.h>
#include <unistd.h>
#include <algorithm>
#include <charconv>
#include <deque>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <vector>

using namespace std::string_view_literals;

namespace cb::cgroup::priv {

static std::function<void(std::string_view)> traceCallback;

void setTraceCallback(std::function<void(std::string_view)> cb) {
    traceCallback = std::move(cb);
}

bool file_exists(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}

uint64_t stouint64(std::string_view view) {
    uint64_t ret;
    auto [ptr, ec] = std::from_chars(view.begin(), view.end(), ret);
    if (ec == std::errc()) {
        return ret;
    }
    (void)ptr;
    return 0;
}

std::chrono::microseconds ticks_to_microseconds(uint64_t ticks, long user_hz) {
    if (user_hz <= 0) {
        return std::chrono::microseconds{0};
    }
    const auto hz = static_cast<uint64_t>(user_hz);
    constexpr uint64_t usec_per_sec = 1'000'000ULL;
    if (ticks <= std::numeric_limits<uint64_t>::max() / usec_per_sec) {
        return std::chrono::microseconds{(ticks * usec_per_sec) / hz};
    }
    const auto seconds = ticks / hz;
    const auto remainder = ticks % hz;
    return std::chrono::microseconds{(seconds * usec_per_sec) +
                                     ((remainder * usec_per_sec) / hz)};
}

size_t calculate_cpu_quota_percent(uint64_t quota, uint64_t period) {
    if (period == 0) {
        return 0;
    }
    constexpr uint64_t percent_scale = 100ULL;
    if (quota <= std::numeric_limits<uint64_t>::max() / percent_scale) {
        return static_cast<size_t>((quota * percent_scale) / period);
    }
    const auto whole = quota / period;
    const auto remainder = quota % period;
    // remainder < period, so the fractional part is in [0, 99]. When
    // remainder * 100 would overflow, divide by a truncated period / 100
    // instead; that may round up to 100, so clamp it to keep the result
    // below the next whole percent.
    const auto fractional =
            (remainder <= std::numeric_limits<uint64_t>::max() / percent_scale)
                    ? (remainder * percent_scale) / period
                    : std::min(remainder / (period / percent_scale),
                               percent_scale - 1);
    return static_cast<size_t>((whole * percent_scale) + fractional);
}

struct MountEntry {
    enum class Version { V1, V2 };
    MountEntry(std::string_view t, const std::string& p, std::string o)
        : type(t == "cgroup2" ? Version::V2 : Version::V1),
          path(p),
          option(std::move(o)) {
    }
    const Version type;
    const std::filesystem::path path;
    const std::string option;
};

/// Read out the cgroups entries from /proc/mounts
/// throws std::system_error on errors
static std::vector<MountEntry> parse_proc_mounts(const std::string root) {
    std::vector<MountEntry> ret;
    if (traceCallback) {
        traceCallback(fmt::format("Parsing {}/proc/mounts", root));
    }
    cb::io::tokenizeFileLineByLine(
            root + "/proc/mounts", [&ret, &root](const auto& parts) {
                // pick out the lines which looks like:
                //   [something] /sys/fs/cgroup cgroup[2] rw,nosuid,optionblah
                if (parts.size() > 3 &&
                    parts[2].find("cgroup") != std::string::npos) {
                    if (traceCallback) {
                        traceCallback(fmt::format("Using entry {} {} {}",
                                                  parts[2],
                                                  parts[1],
                                                  parts[3]));
                    }
                    ret.emplace_back(std::string(parts[2]),
                                     root + std::string(parts[1]),
                                     std::string(parts[3]));
                }
                return true;
            });
    return ret;
}

static bool search_file(pid_t pid, const std::filesystem::path& file) {
    bool found = false;
    const auto textual = std::to_string(pid);
    try {
        cb::io::tokenizeFileLineByLine(
                file, [&found, &textual](const auto& parts) {
                    if (!parts.empty() && parts.front() == textual) {
                        found = true;
                        return false;
                    }
                    return true;
                });
    } catch (const std::exception& exception) {
        if (traceCallback) {
            traceCallback(
                    fmt::format("Exception occurred while reading \"{}\": {}",
                                file.generic_string(),
                                exception.what()));
        }
    }
    return found;
}

/**
 * Search the subtree from root for all the cgroup.procs files where the
 * current process is located.
 *
 * @param root the root directory to search in
 * @param pid the pid to search for
 * @return the path to where I found the pid registered
 * @throws std::system_error for io errors
 */
static std::optional<std::filesystem::path> find_cgroup_path(
        const std::filesystem::path& root, pid_t pid) {
    if (traceCallback) {
        traceCallback(fmt::format(
                "Try to locate my pid ({}) in {}", pid, root.generic_string()));
    }

    std::deque<std::filesystem::path> paths;
    paths.push_back(root);
    while (!paths.empty()) {
        auto path = paths.front();
        paths.pop_front();

        if (file_exists(path)) {
            auto file = path / "cgroup.procs";
            if (file_exists(file) && search_file(pid, file)) {
                if (traceCallback) {
                    traceCallback(fmt::format("Found it in {}",
                                              file.generic_string()));
                }
                return path;
            }

            std::error_code ec;
            for (const auto& entry :
                 std::filesystem::directory_iterator(path, ec)) {
                if (is_directory(entry, ec) && !is_symlink(entry, ec)) {
                    paths.push_back(entry.path());
                }
            }
        }
    }

    if (traceCallback) {
        traceCallback("Pid not found anywhere"sv);
    }
    return {};
}

/**
 * A single line from /proc/<pid>/cgroup, which has the format
 * "hierarchy-ID:controller-list:cgroup-path" (see cgroups(7)).
 */
struct ProcCgroupEntry {
    /** The hierarchy ID ("0" for the cgroup v2 unified hierarchy) */
    std::string hierarchy;
    /** Comma separated list of controllers (empty for cgroup v2) */
    std::string controllers;
    /** The cgroup path relative to the hierarchy's mount point */
    std::string path;
};

/**
 * Parse /proc/<pid>/cgroup entries to use as a fast-path hint before
 * falling back to a full BFS traversal of cgroup mount points.
 *
 * @param root Optional root directory prefix for unit tests
 * @param pid The process ID to inspect
 * @return Parsed entries, or empty if the file is unavailable
 */
static std::vector<ProcCgroupEntry> parse_proc_cgroup(const std::string& root,
                                                      pid_t pid) {
    std::vector<ProcCgroupEntry> entries;
    const auto file = std::filesystem::path(root.empty() ? "/" : root) /
                      "proc" / std::to_string(pid) / "cgroup";
    if (!file_exists(file)) {
        return entries;
    }

    if (traceCallback) {
        traceCallback(fmt::format("Parsing {}", file.generic_string()));
    }

    try {
        cb::io::tokenizeFileLineByLine(
                file,
                [&entries](const auto& parts) {
                    if (parts.size() < 3) {
                        return true;
                    }
                    std::string path(parts[2]);
                    for (size_t idx = 3; idx < parts.size(); ++idx) {
                        path.push_back(':');
                        path.append(parts[idx]);
                    }
                    entries.push_back({std::string(parts[0]),
                                       std::string(parts[1]),
                                       std::move(path)});
                    return true;
                },
                ':');
    } catch (const std::exception& exception) {
        if (traceCallback) {
            traceCallback(
                    fmt::format("Exception occurred while reading \"{}\": {}",
                                file.generic_string(),
                                exception.what()));
        }
        entries.clear();
    }

    return entries;
}

/**
 * Try to locate the cgroup directory for a mount point directly using
 * entries from /proc/<pid>/cgroup.
 *
 * @param mount The cgroup mount point entry
 * @param proc_entries Parsed /proc/<pid>/cgroup entries
 * @param pid The process ID to verify in cgroup.procs
 * @return The cgroup directory if verified, or std::nullopt on miss
 */
static std::optional<std::filesystem::path> find_cgroup_path_from_proc(
        const MountEntry& mount,
        const std::vector<ProcCgroupEntry>& proc_entries,
        pid_t pid) {
    const auto mount_options = cb::string::split(mount.option, ',');

    for (const auto& entry : proc_entries) {
        bool match = false;
        if (mount.type == MountEntry::Version::V2) {
            match = (entry.hierarchy == "0" && entry.controllers.empty());
        } else if (!entry.controllers.empty()) {
            const auto controllers = cb::string::split(entry.controllers, ',');
            for (const auto& controller : controllers) {
                for (const auto& opt : mount_options) {
                    if (controller == opt) {
                        match = true;
                        break;
                    }
                }
                if (match) {
                    break;
                }
            }
        }

        if (!match) {
            continue;
        }

        std::string_view relative = entry.path;
        while (!relative.empty() && relative.front() == '/') {
            relative.remove_prefix(1);
        }

        const auto candidate =
                relative.empty() ? mount.path : (mount.path / relative);
        const auto procs_file = candidate / "cgroup.procs";
        if (file_exists(procs_file) && search_file(pid, procs_file)) {
            if (traceCallback) {
                traceCallback(fmt::format("Found it via /proc/{}/cgroup in {}",
                                          pid,
                                          procs_file.generic_string()));
            }
            return candidate;
        }
    }

    return {};
}

struct MemoryStatFields {
    size_t cache = 0;
    size_t active_file = 0;
    size_t inactive_file = 0;
};

/**
 * Tokenize a memory.stat file line by line (if it exists), emitting a trace
 * message before reading it.
 *
 * @param file The memory.stat file to read
 * @param callback Called for each line; return false to stop parsing
 */
static void tokenize_memory_stat(
        const std::filesystem::path& file,
        std::function<bool(const std::vector<std::string_view>&)> callback) {
    if (!file_exists(file)) {
        return;
    }

    if (traceCallback) {
        traceCallback(fmt::format("Try to read {}", file.generic_string()));
    }

    cb::io::tokenizeFileLineByLine(file, std::move(callback));
}

/**
 * Read the cache, active_file and inactive_file fields from memory.stat in
 * a single pass, stopping as soon as all of them are found.
 *
 * @param file The memory.stat file to read
 * @param cache_key The name of the cache field ("cache" for V1, "file" for
 *                  V2)
 * @return The fields found (missing fields are 0)
 */
static MemoryStatFields read_memory_stat(const std::filesystem::path& file,
                                         std::string_view cache_key) {
    MemoryStatFields fields;
    bool found_cache = false;
    bool found_active = false;
    bool found_inactive = false;
    tokenize_memory_stat(file, [&](const auto& parts) {
        if (parts.size() > 1) {
            if (!found_cache && parts[0] == cache_key) {
                fields.cache = stouint64(parts[1]);
                found_cache = true;
            } else if (!found_active && parts[0] == "active_file") {
                fields.active_file = stouint64(parts[1]);
                found_active = true;
            } else if (!found_inactive && parts[0] == "inactive_file") {
                fields.inactive_file = stouint64(parts[1]);
                found_inactive = true;
            }
        }
        return !(found_cache && found_active && found_inactive);
    });
    return fields;
}

/**
 * Read a single field from memory.stat, stopping as soon as it is found.
 *
 * @param file The memory.stat file to read
 * @param key The name of the field to read
 * @return The value of the field, or 0 if not found
 */
static size_t read_memory_stat_field(const std::filesystem::path& file,
                                     std::string_view key) {
    size_t value = 0;
    tokenize_memory_stat(file, [&value, key](const auto& parts) {
        if (parts.size() > 1 && parts[0] == key) {
            value = stouint64(parts[1]);
            return false;
        }
        return true;
    });
    return value;
}

class ControlGroupV1 : public ControlGroup {
public:
    ControlGroupV1(std::filesystem::path root) : ControlGroup(root) {
        user_hz = sysconf(_SC_CLK_TCK);
        if (user_hz == -1) {
            if (traceCallback) {
                traceCallback(
                        "sysconf(_SC_CLK_TCK) returned -1. Default to 100"sv);
            }
            user_hz = 100;
        }
    }

    void add_entry(const std::filesystem::path& path,
                   std::string_view options) {
        auto tokens = cb::string::split(options, ',');
        for (const auto& token : tokens) {
            if (token == "cpu") {
                if (traceCallback) {
                    traceCallback(fmt::format("Adding cpu controller from {}",

                                              path.generic_string()));
                }
                cpu = path;
            }
            if (token == "cpuacct") {
                if (traceCallback) {
                    traceCallback(
                            fmt::format("Adding cpuacct controller from {}",
                                        path.generic_string()));
                }
                cpuacct = path;
            }
            if (token == "memory") {
                if (traceCallback) {
                    traceCallback(
                            fmt::format("Adding memory controller from {}",
                                        path.generic_string()));
                }
                memory = path;
            }
        }
    }

    Version get_version() override {
        return Version::V1;
    }

    CpuStat get_cpu_stats() override {
        CpuStat stats;

        if (cpuacct) {
            auto fname = *cpuacct / "cpuacct.stat";
            if (file_exists(fname)) {
                if (traceCallback) {
                    traceCallback(fmt::format("Try to read {}",
                                              fname.generic_string()));
                }
                cb::io::tokenizeFileLineByLine(
                        fname, [&stats, this](const auto& parts) {
                            if (parts.size() < 2) {
                                return true;
                            }

                            // CPU time is reported in the units defined by
                            // the USER_HZ variable (for some weird reason).
                            // This value is typically set to 100
                            if (parts.front() == "user") {
                                stats.user = ticks_to_microseconds(
                                        stouint64(parts[1]), user_hz);
                            } else if (parts.front() == "system") {
                                stats.system = ticks_to_microseconds(
                                        stouint64(parts[1]), user_hz);
                            }
                            return true;
                        });
            }
            fname = *cpuacct / "cpuacct.usage";
            if (file_exists(fname)) {
                if (traceCallback) {
                    traceCallback(fmt::format("Try to read {}",
                                              fname.generic_string()));
                }
                cb::io::tokenizeFileLineByLine(
                        fname, [&stats](const auto& parts) {
                            if (parts.size() < 1) {
                                return true;
                            }

                            // Total CPU time (in nanoseconds)
                            stats.usage = std::chrono::microseconds{
                                    stouint64(parts.front()) / 1000};
                            return true;
                        });
            }
        }

        if (cpu) {
            auto fname = *cpu / "cpu.stat";
            if (file_exists(fname)) {
                if (traceCallback) {
                    traceCallback(fmt::format("Try to read {}",
                                              fname.generic_string()));
                }
                cb::io::tokenizeFileLineByLine(
                        fname, [&stats](const auto& parts) {
                            if (parts.size() < 2) {
                                return true;
                            }
                            if (parts.front() == "nr_periods") {
                                stats.nr_periods = stouint64(parts[1]);
                            } else if (parts.front() == "nr_throttled") {
                                stats.nr_throttled = stouint64(parts[1]);
                            } else if (parts.front() == "throttled_time") {
                                stats.throttled = std::chrono::duration_cast<
                                        std::chrono::microseconds>(
                                        std::chrono::nanoseconds{
                                                stouint64(parts[1])});
                            } else if (parts.front() == "nr_bursts") {
                                stats.nr_bursts = stouint64(parts[1]);
                            } else if (parts.front() == "burst_time") {
                                stats.burst = std::chrono::duration_cast<
                                        std::chrono::microseconds>(
                                        std::chrono::nanoseconds{
                                                stouint64(parts[1])});
                            }
                            return true;
                        });
            }
        }

        return stats;
    }

    size_t get_max_memory() override {
        if (!memory) {
            return 0;
        }

        auto fname = *memory / "memory.limit_in_bytes";
        if (file_exists(fname)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", fname.generic_string()));
            }
            size_t num = 0;
            cb::io::tokenizeFileLineByLine(fname, [&num](const auto& parts) {
                if (!parts.empty() && parts[0] != "-1") {
                    num = stouint64(parts[0]);
                }
                return true;
            });
            if (num != 0) {
                return num;
            }
        }

        return 0;
    }

    size_t get_current_memory() override {
        if (!memory) {
            return 0;
        }

        auto fname = *memory / "memory.usage_in_bytes";
        if (file_exists(fname)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", fname.generic_string()));
            }
            size_t num = 0;
            cb::io::tokenizeFileLineByLine(fname, [&num](const auto& parts) {
                if (!parts.empty()) {
                    num = stouint64(parts[0]);
                }
                return true;
            });
            if (num != 0) {
                return num;
            }
        }

        return 0;
    }

    size_t get_current_cache_memory() override {
        if (!memory) {
            return 0;
        }
        return read_memory_stat_field(*memory / "memory.stat", "cache");
    }

    size_t get_current_active_file_memory() override {
        if (!memory) {
            return 0;
        }
        return read_memory_stat_field(*memory / "memory.stat", "active_file");
    }

    size_t get_current_inactive_file_memory() override {
        if (!memory) {
            return 0;
        }
        return read_memory_stat_field(*memory / "memory.stat", "inactive_file");
    }

    MemInfo get_mem_info() override {
        const auto stat =
                memory ? read_memory_stat(*memory / "memory.stat", "cache")
                       : MemoryStatFields{};
        return {get_max_memory(),
                get_current_memory(),
                stat.cache,
                stat.active_file,
                stat.inactive_file};
    }

    std::optional<PressureData> get_pressure_data(PressureType type) override {
        return {};
    }

    bool hasController() {
        return cpu || cpuacct || memory;
    }

protected:
    size_t get_available_cpu_count_from_quota() override {
        if (!cpu) {
            return 0;
        }

        auto fname = *cpu / "cpu.cfs_period_us";
        size_t period = 100000;
        if (file_exists(fname)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", fname.generic_string()));
            }
            cb::io::tokenizeFileLineByLine(fname, [&period](const auto& parts) {
                if (!parts.empty()) {
                    period = stouint64(parts[0]);
                }
                return true;
            });
        }
        if (period == 0) {
            // Invalid period, but we don't want to end up with dividing
            // on 0
            return 0;
        }

        fname = *cpu / "cpu.cfs_quota_us";
        if (file_exists(fname)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", fname.generic_string()));
            }
            size_t num = 0;
            cb::io::tokenizeFileLineByLine(
                    fname, [&num, period](const auto& parts) {
                        if (!parts.empty() && parts[0] != "-1") {
                            const auto quota = stouint64(parts[0]);
                            num = calculate_cpu_quota_percent(quota, period);
                        }
                        return true;
                    });
            if (num != 0) {
                return num;
            }
        }

        return 0;
    }

public:
    long user_hz;
    /// The location of the cpu controller if available
    std::optional<std::filesystem::path> cpu;
    /// The location of the cpu accounting controller if available
    std::optional<std::filesystem::path> cpuacct;
    /// The location of the memory controller if available
    std::optional<std::filesystem::path> memory;
};

class ControlGroupV2 : public ControlGroup {
public:
    ControlGroupV2(std::filesystem::path root, std::filesystem::path path)
        : ControlGroup(std::move(root)), directory(std::move(path)) {
        if (traceCallback) {
            traceCallback(fmt::format("Add V2 controller at {}",
                                      directory.generic_string()));
        }
    }

    Version get_version() override {
        return Version::V2;
    }

    CpuStat get_cpu_stats() override {
        CpuStat stats;

        auto file = directory / "cpu.stat";
        if (file_exists(file)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", file.generic_string()));
            }
            cb::io::tokenizeFileLineByLine(file, [&stats](const auto& parts) {
                if (parts.size() < 2) {
                    return true;
                }

                if (parts.front() == "usage_usec") {
                    stats.usage =
                            std::chrono::microseconds{stouint64(parts[1])};
                } else if (parts.front() == "user_usec") {
                    stats.user = std::chrono::microseconds{stouint64(parts[1])};
                } else if (parts.front() == "system_usec") {
                    stats.system =
                            std::chrono::microseconds{stouint64(parts[1])};
                } else if (parts.front() == "nr_periods") {
                    stats.nr_periods = stouint64(parts[1]);
                } else if (parts.front() == "nr_throttled") {
                    stats.nr_throttled = stouint64(parts[1]);
                } else if (parts.front() == "throttled_usec") {
                    stats.throttled =
                            std::chrono::microseconds{stouint64(parts[1])};
                } else if (parts.front() == "nr_bursts") {
                    stats.nr_bursts = stouint64(parts[1]);
                } else if (parts.front() == "burst_usec") {
                    stats.burst =
                            std::chrono::microseconds{stouint64(parts[1])};
                }
                return true;
            });
        }

        return stats;
    }

    size_t get_max_memory() override {
        auto file = directory / "memory.max";
        if (file_exists(file)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", file.generic_string()));
            }
            size_t num = 0;
            cb::io::tokenizeFileLineByLine(file, [&num](const auto& parts) {
                if (!parts.empty() && parts[0] != "max") {
                    num = stouint64(parts[0]);
                }
                return true;
            });
            if (num != 0) {
                return num;
            }
        }

        return 0;
    }

    size_t get_current_memory() override {
        auto file = directory / "memory.current";
        if (file_exists(file)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", file.generic_string()));
            }
            size_t num = 0;
            cb::io::tokenizeFileLineByLine(file, [&num](const auto& parts) {
                if (!parts.empty()) {
                    num = stouint64(parts[0]);
                }
                return true;
            });
            if (num != 0) {
                return num;
            }
        }
        return 0;
    }

    size_t get_current_cache_memory() override {
        return read_memory_stat_field(directory / "memory.stat", "file");
    }

    size_t get_current_active_file_memory() override {
        return read_memory_stat_field(directory / "memory.stat", "active_file");
    }

    size_t get_current_inactive_file_memory() override {
        return read_memory_stat_field(directory / "memory.stat",
                                      "inactive_file");
    }

    MemInfo get_mem_info() override {
        const auto stat = read_memory_stat(directory / "memory.stat", "file");
        return {get_max_memory(),
                get_current_memory(),
                stat.cache,
                stat.active_file,
                stat.inactive_file};
    }

    std::optional<PressureData> get_pressure_data(PressureType type) override {
        switch (type) {
        case PressureType::Cpu:
            return get_pressure_data_from_file(
                    directory / "cpu.pressure", PressureType::Cpu, false);
        case PressureType::Io:
            return get_pressure_data_from_file(
                    directory / "io.pressure", PressureType::Io, false);
        case PressureType::Memory:
            return get_pressure_data_from_file(
                    directory / "memory.pressure", PressureType::Memory, false);
        }

        throw std::invalid_argument("get_pressure_data(): Invalid type: " +
                                    std::to_string(int(type)));
    }

protected:
    size_t get_available_cpu_count_from_quota() override {
        auto file = directory / "cpu.max";
        if (file_exists(file)) {
            if (traceCallback) {
                traceCallback(
                        fmt::format("Try to read {}", file.generic_string()));
            }
            size_t num = 0;
            cb::io::tokenizeFileLineByLine(file, [&num](const auto& parts) {
                if (parts.size() > 1 && parts[0] != "max") {
                    const auto quota = stouint64(parts[0]);
                    const auto period = stouint64(parts[1]);
                    num = calculate_cpu_quota_percent(quota, period);
                }
                return true;
            });
            if (num != 0) {
                return num;
            }
        }

        return 0;
    }

    const std::filesystem::path directory;
};

std::unique_ptr<ControlGroup> make_control_group(std::string root, pid_t pid) {
    auto mounts = priv::parse_proc_mounts(root);
    const auto proc_entries = priv::parse_proc_cgroup(root, pid);

    auto ret = std::make_unique<ControlGroupV1>(root.empty() ? "/" : root);
    if (traceCallback) {
        traceCallback("Try to configure V1 control groups"sv);
    }
    for (const auto& mp : mounts) {
        if (mp.type == priv::MountEntry::Version::V1) {
            auto path = find_cgroup_path_from_proc(mp, proc_entries, pid);
            if (!path) {
                path = find_cgroup_path(mp.path, pid);
            }
            if (path) {
                ret->add_entry(*path, mp.option);
            }
        }
    }

    if (ret->hasController()) {
        // At least one of them was for a V1 (and we don't support a mix)
        return std::unique_ptr<ControlGroup>{ret.release()};
    }

    if (traceCallback) {
        traceCallback("No V1 control groups found. Try to configure V2"sv);
    }
    for (const auto& mp : mounts) {
        if (mp.type == priv::MountEntry::Version::V2) {
            auto path = find_cgroup_path_from_proc(mp, proc_entries, pid);
            if (!path) {
                path = find_cgroup_path(mp.path, pid);
            }
            if (path) {
                return std::unique_ptr<ControlGroup>{
                        new ControlGroupV2(root.empty() ? "/" : root, *path)};
            }
        }
    }

    if (traceCallback) {
        traceCallback("No V1 or V2 control groups found"sv);
    }
    return std::unique_ptr<ControlGroup>{ret.release()};
}

} // namespace cb::cgroup::priv
