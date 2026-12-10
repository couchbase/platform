/*
 *    Copyright 2021-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include "cgroup_private.h"

#include <cgroup/cgroup.h>
#include <folly/portability/GTest.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace cb::cgroup;

class V1 : public ::testing::Test {
protected:
    void SetUp() override {
        test_directory = std::filesystem::path(SOURCE_ROOT) / "test" / "v1";
        instance = cb::cgroup::priv::make_control_group(
                test_directory.generic_string(), pid_t{1});
    }

    std::filesystem::path test_directory;
    std::unique_ptr<cb::cgroup::ControlGroup> instance;
};

class V2 : public ::testing::Test {
protected:
    void SetUp() override {
        test_directory = std::filesystem::path(SOURCE_ROOT) / "test" / "v2";
        instance = cb::cgroup::priv::make_control_group(
                test_directory.generic_string(), pid_t{2});
    }

    std::filesystem::path test_directory;
    std::unique_ptr<cb::cgroup::ControlGroup> instance;
};

enum class Version { V1 = 1, V2 };

/// We map to CGroup V1 if we fail to find the pid in any cgroup2
/// Verify that we behave correctly if the process isn't part of any
/// cgroup.procs file
class NoCgroupFound : public ::testing::TestWithParam<Version> {
protected:
    void SetUp() override {
        switch (GetParam()) {
        case Version::V1:
            test_directory = std::filesystem::path(SOURCE_ROOT) / "test" / "v1";
            break;
        case Version::V2:
            test_directory = std::filesystem::path(SOURCE_ROOT) / "test" / "v2";
            break;
        }
        instance = cb::cgroup::priv::make_control_group(
                test_directory.generic_string(), pid_t{3});
    }

    std::filesystem::path test_directory;
    std::unique_ptr<cb::cgroup::ControlGroup> instance;
};

TEST_F(V1, Version) {
    EXPECT_EQ(ControlGroup::Version::V1, instance->get_version());
}

TEST_F(V1, TestCpuQuota) {
    EXPECT_EQ(250, instance->get_available_cpu());
}

TEST_F(V1, TestMaxMemory) {
    EXPECT_EQ(17179869184, instance->get_max_memory());
}

TEST_F(V1, TestCurrentMemory) {
    EXPECT_EQ(6852075520, instance->get_current_memory());
}

TEST_F(V1, TestCurrentCache) {
    EXPECT_EQ(5943459840, instance->get_current_cache_memory());
}

TEST_F(V1, TestCurrentActiveFileMemory) {
    EXPECT_EQ(1750560768, instance->get_current_active_file_memory());
}

TEST_F(V1, TestCurrentInactiveFileMemory) {
    EXPECT_EQ(4192505856, instance->get_current_inactive_file_memory());
}

TEST_F(V1, TestMemInfo) {
    size_t memory_stat_reads = 0;
    ControlGroup::setTraceCallback([&memory_stat_reads](std::string_view msg) {
        if (msg.find("memory.stat") != std::string_view::npos) {
            ++memory_stat_reads;
        }
    });
    auto meminfo = instance->get_mem_info();
    ControlGroup::setTraceCallback({});

    EXPECT_EQ(1, memory_stat_reads);
    EXPECT_EQ(17179869184, meminfo.max);
    EXPECT_EQ(6852075520, meminfo.current);
    EXPECT_EQ(5943459840, meminfo.cache);
    EXPECT_EQ(1750560768, meminfo.active_file);
    EXPECT_EQ(4192505856, meminfo.inactive_file);
}

TEST_F(V1, TestCpuStat) {
    auto cpu = instance->get_cpu_stats();
    EXPECT_EQ(205950000, cpu.system.count());
    EXPECT_EQ(3168700000, cpu.user.count());
    EXPECT_EQ(3321492315, cpu.usage.count());
    EXPECT_EQ(0, cpu.burst.count());
    EXPECT_EQ(0, cpu.nr_bursts);
    EXPECT_EQ(6807531343, cpu.throttled.count());
    EXPECT_EQ(12651, cpu.nr_throttled);
    EXPECT_EQ(13498, cpu.nr_periods);
}

TEST_F(V1, TestPressureCpu) {
    EXPECT_FALSE(instance->get_pressure_data(PressureType::Cpu));
}

TEST_F(V1, TestPressureIo) {
    EXPECT_FALSE(instance->get_pressure_data(PressureType::Io));
}

TEST_F(V1, TestPressureMemory) {
    EXPECT_FALSE(instance->get_pressure_data(PressureType::Memory));
}

TEST_F(V1, TestSystemPressureCpu) {
    // some avg10=78.29 avg60=75.76 avg300=66.71 total=733785593
    // full avg10=0.00 avg60=0.00 avg300=0.00 total=0
    auto pressure = instance->get_system_pressure_data(PressureType::Cpu);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(78.29f, data.some.avg10);
    EXPECT_EQ(75.76f, data.some.avg60);
    EXPECT_EQ(66.71f, data.some.avg300);
    EXPECT_EQ(733785593ULL, data.some.total_stall_time.count());
    // Full is undefined for CPU at the system level and set to 0
    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.0f, data.full.avg60);
    EXPECT_EQ(0.0f, data.full.avg300);
    EXPECT_EQ(0ULL, data.full.total_stall_time.count());
}

/// Test that the JSON conversion of a pressure metric don't crash
TEST_F(V1, TestPressureToJson) {
    // some avg10=78.29 avg60=75.76 avg300=66.71 total=733785593
    // full avg10=0.00 avg60=0.00 avg300=0.00 total=0
    auto pressure = instance->get_system_pressure_data(PressureType::Cpu);
    ASSERT_TRUE(pressure);
    nlohmann::json json = pressure->some;
    EXPECT_EQ("78.29", json["avg10"]);
    EXPECT_EQ("75.76", json["avg60"]);
    EXPECT_EQ("66.71", json["avg300"]);
}

TEST_F(V1, TestSystemPressureIo) {
    // some avg10=0.01 avg60=0.03 avg300=0.00 total=6691960
    // full avg10=0.00 avg60=0.00 avg300=0.00 total=4176792
    auto pressure = instance->get_system_pressure_data(PressureType::Io);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(0.01f, data.some.avg10);
    EXPECT_EQ(0.03f, data.some.avg60);
    EXPECT_EQ(0.0f, data.some.avg300);
    EXPECT_EQ(6691960ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.0f, data.full.avg60);
    EXPECT_EQ(0.0f, data.full.avg300);
    EXPECT_EQ(4176792ULL, data.full.total_stall_time.count());
}

TEST_F(V1, TestSystemPressureMemory) {
    // some avg10=0.00 avg60=0.04 avg300=0.08 total=855273
    // full avg10=0.00 avg60=0.02 avg300=0.04 total=527201
    auto pressure = instance->get_system_pressure_data(PressureType::Memory);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(0.0f, data.some.avg10);
    EXPECT_EQ(0.04f, data.some.avg60);
    EXPECT_EQ(0.08f, data.some.avg300);
    EXPECT_EQ(855273ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.02f, data.full.avg60);
    EXPECT_EQ(0.04f, data.full.avg300);
    EXPECT_EQ(527201ULL, data.full.total_stall_time.count());
}

TEST_F(V2, Version) {
    EXPECT_EQ(ControlGroup::Version::V2, instance->get_version());
}

TEST_F(V2, TestCpuQuota) {
    EXPECT_EQ(250, instance->get_available_cpu());
}

TEST_F(V2, TestMaxMemory) {
    EXPECT_EQ(8589934592, instance->get_max_memory());
}

TEST_F(V2, TestCurrentMemory) {
    EXPECT_EQ(2766684160, instance->get_current_memory());
}

TEST_F(V2, TestCurrentCache) {
    EXPECT_EQ(590389248, instance->get_current_cache_memory());
}

TEST_F(V2, TestCurrentActiveFileMemory) {
    EXPECT_EQ(548282368, instance->get_current_active_file_memory());
}

TEST_F(V2, TestCurrentInactiveFileMemory) {
    EXPECT_EQ(42106880, instance->get_current_inactive_file_memory());
}

TEST_F(V2, TestMemInfo) {
    size_t memory_stat_reads = 0;
    ControlGroup::setTraceCallback([&memory_stat_reads](std::string_view msg) {
        if (msg.find("memory.stat") != std::string_view::npos) {
            ++memory_stat_reads;
        }
    });
    auto meminfo = instance->get_mem_info();
    ControlGroup::setTraceCallback({});

    EXPECT_EQ(1, memory_stat_reads);
    EXPECT_EQ(8589934592, meminfo.max);
    EXPECT_EQ(2766684160, meminfo.current);
    EXPECT_EQ(590389248, meminfo.cache);
    EXPECT_EQ(548282368, meminfo.active_file);
    EXPECT_EQ(42106880, meminfo.inactive_file);
}

TEST_F(V2, TestCpuStat) {
    auto cpu = instance->get_cpu_stats();
    EXPECT_EQ(42293504, cpu.system.count());
    EXPECT_EQ(486652575, cpu.user.count());
    EXPECT_EQ(528946079, cpu.usage.count());
    EXPECT_EQ(2261444, cpu.throttled.count());
    EXPECT_EQ(222, cpu.nr_throttled);
    EXPECT_EQ(2914, cpu.nr_periods);
    EXPECT_EQ(0, cpu.nr_bursts);
    EXPECT_EQ(0, cpu.burst.count());
}

TEST_F(V2, TestPressureCpu) {
    // some avg10=65.95 avg60=69.61 avg300=60.79 total=576908731
    // full avg10=32.86 avg60=32.71 avg300=30.53 total=338250181
    auto pressure = instance->get_pressure_data(PressureType::Cpu);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(65.95f, data.some.avg10);
    EXPECT_EQ(69.61f, data.some.avg60);
    EXPECT_EQ(60.79f, data.some.avg300);
    EXPECT_EQ(576908731ULL, data.some.total_stall_time.count());

    EXPECT_EQ(32.86f, data.full.avg10);
    EXPECT_EQ(32.71f, data.full.avg60);
    EXPECT_EQ(30.53f, data.full.avg300);
    EXPECT_EQ(338250181ULL, data.full.total_stall_time.count());
}

TEST_F(V2, TestPressureIo) {
    // some avg10=0.60 avg60=1.30 avg300=0.76 total=4120174
    // full avg10=0.60 avg60=1.28 avg300=0.75 total=4106664
    auto pressure = instance->get_pressure_data(PressureType::Io);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(0.6f, data.some.avg10);
    EXPECT_EQ(1.3f, data.some.avg60);
    EXPECT_EQ(0.76f, data.some.avg300);
    EXPECT_EQ(4120174ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.6f, data.full.avg10);
    EXPECT_EQ(1.28f, data.full.avg60);
    EXPECT_EQ(0.75f, data.full.avg300);
    EXPECT_EQ(4106664ULL, data.full.total_stall_time.count());
}

TEST_F(V2, TestPressureMemory) {
    // some avg10=1.05 avg60=0.29 avg300=0.06 total=446327
    // full avg10=0.36 avg60=0.11 avg300=0.02 total=308567
    auto pressure = instance->get_pressure_data(PressureType::Memory);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(1.05f, data.some.avg10);
    EXPECT_EQ(0.29f, data.some.avg60);
    EXPECT_EQ(0.06f, data.some.avg300);
    EXPECT_EQ(446327ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.36f, data.full.avg10);
    EXPECT_EQ(0.11f, data.full.avg60);
    EXPECT_EQ(0.02f, data.full.avg300);
    EXPECT_EQ(308567ULL, data.full.total_stall_time.count());
}

TEST_F(V2, TestSystemPressureCpu) {
    // some avg10=78.29 avg60=75.76 avg300=66.71 total=733785593
    // full avg10=0.00 avg60=0.00 avg300=0.00 total=0
    auto pressure = instance->get_system_pressure_data(PressureType::Cpu);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(78.29f, data.some.avg10);
    EXPECT_EQ(75.76f, data.some.avg60);
    EXPECT_EQ(66.71f, data.some.avg300);
    EXPECT_EQ(733785593ULL, data.some.total_stall_time.count());
    // Full is undefined for CPU at the system level and set to 0
    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.0f, data.full.avg60);
    EXPECT_EQ(0.0f, data.full.avg300);
    EXPECT_EQ(0ULL, data.full.total_stall_time.count());
}

TEST_F(V2, TestSystemPressureIo) {
    // some avg10=0.01 avg60=0.03 avg300=0.00 total=6691960
    // full avg10=0.00 avg60=0.00 avg300=0.00 total=4176792
    auto pressure = instance->get_system_pressure_data(PressureType::Io);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(0.01f, data.some.avg10);
    EXPECT_EQ(0.03f, data.some.avg60);
    EXPECT_EQ(0.0f, data.some.avg300);
    EXPECT_EQ(6691960ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.0f, data.full.avg60);
    EXPECT_EQ(0.0f, data.full.avg300);
    EXPECT_EQ(4176792ULL, data.full.total_stall_time.count());
}

TEST_F(V2, TestSystemPressureMemory) {
    // some avg10=0.00 avg60=0.04 avg300=0.08 total=855273
    // full avg10=0.00 avg60=0.02 avg300=0.04 total=527201
    auto pressure = instance->get_system_pressure_data(PressureType::Memory);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(0.0f, data.some.avg10);
    EXPECT_EQ(0.04f, data.some.avg60);
    EXPECT_EQ(0.08f, data.some.avg300);
    EXPECT_EQ(855273ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.02f, data.full.avg60);
    EXPECT_EQ(0.04f, data.full.avg300);
    EXPECT_EQ(527201ULL, data.full.total_stall_time.count());
}

TEST_P(NoCgroupFound, TestCpuQuota) {
    EXPECT_LE(100, instance->get_available_cpu());
}

TEST_P(NoCgroupFound, TestMaxMemory) {
    EXPECT_EQ(0, instance->get_max_memory());
}

TEST_P(NoCgroupFound, TestCurrentMemory) {
    EXPECT_EQ(0, instance->get_current_memory());
}

TEST_P(NoCgroupFound, TestCurrentCache) {
    EXPECT_EQ(0, instance->get_current_cache_memory());
}

TEST_P(NoCgroupFound, TestCurrentActiveFileMemory) {
    EXPECT_EQ(0, instance->get_current_active_file_memory());
}

TEST_P(NoCgroupFound, TestCurrentInactiveFileMemory) {
    EXPECT_EQ(0, instance->get_current_inactive_file_memory());
}

TEST_P(NoCgroupFound, TestMemInfo) {
    auto meminfo = instance->get_mem_info();
    EXPECT_EQ(0, meminfo.max);
    EXPECT_EQ(0, meminfo.current);
    EXPECT_EQ(0, meminfo.cache);
    EXPECT_EQ(0, meminfo.active_file);
    EXPECT_EQ(0, meminfo.inactive_file);
}

TEST_P(NoCgroupFound, TestCpuStat) {
    auto cpu = instance->get_cpu_stats();
    EXPECT_EQ(0, cpu.system.count());
    EXPECT_EQ(0, cpu.user.count());
    EXPECT_EQ(0, cpu.usage.count());
    EXPECT_EQ(0, cpu.burst.count());
    EXPECT_EQ(0, cpu.nr_bursts);
    EXPECT_EQ(0, cpu.throttled.count());
    EXPECT_EQ(0, cpu.nr_throttled);
    EXPECT_EQ(0, cpu.nr_periods);
}

TEST_P(NoCgroupFound, TestPressureCpu) {
    EXPECT_FALSE(instance->get_pressure_data(PressureType::Cpu));
}

TEST_P(NoCgroupFound, TestPressureIo) {
    EXPECT_FALSE(instance->get_pressure_data(PressureType::Io));
}

TEST_P(NoCgroupFound, TestPressureMemory) {
    EXPECT_FALSE(instance->get_pressure_data(PressureType::Memory));
}

TEST_P(NoCgroupFound, TestSystemPressureCpu) {
    // some avg10=78.29 avg60=75.76 avg300=66.71 total=733785593
    // full avg10=0.00 avg60=0.00 avg300=0.00 total=0
    auto pressure = instance->get_system_pressure_data(PressureType::Cpu);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(78.29f, data.some.avg10);
    EXPECT_EQ(75.76f, data.some.avg60);
    EXPECT_EQ(66.71f, data.some.avg300);
    EXPECT_EQ(733785593ULL, data.some.total_stall_time.count());
    // Full is undefined for CPU
}

TEST_P(NoCgroupFound, TestSystemPressureIo) {
    // some avg10=0.01 avg60=0.03 avg300=0.00 total=6691960
    // full avg10=0.00 avg60=0.00 avg300=0.00 total=4176792
    auto pressure = instance->get_system_pressure_data(PressureType::Io);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(0.01f, data.some.avg10);
    EXPECT_EQ(0.03f, data.some.avg60);
    EXPECT_EQ(0.0f, data.some.avg300);
    EXPECT_EQ(6691960ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.0f, data.full.avg60);
    EXPECT_EQ(0.0f, data.full.avg300);
    EXPECT_EQ(4176792ULL, data.full.total_stall_time.count());
}

TEST_P(NoCgroupFound, TestSystemPressureMemory) {
    // some avg10=0.00 avg60=0.04 avg300=0.08 total=855273
    // full avg10=0.00 avg60=0.02 avg300=0.04 total=527201
    auto pressure = instance->get_system_pressure_data(PressureType::Memory);
    ASSERT_TRUE(pressure);
    auto data = *pressure;
    EXPECT_EQ(0.0f, data.some.avg10);
    EXPECT_EQ(0.04f, data.some.avg60);
    EXPECT_EQ(0.08f, data.some.avg300);
    EXPECT_EQ(855273ULL, data.some.total_stall_time.count());

    EXPECT_EQ(0.0f, data.full.avg10);
    EXPECT_EQ(0.02f, data.full.avg60);
    EXPECT_EQ(0.04f, data.full.avg300);
    EXPECT_EQ(527201ULL, data.full.total_stall_time.count());
}

INSTANTIATE_TEST_SUITE_P(CGroupsTest,
                         NoCgroupFound,
                         ::testing::Values(Version::V1, Version::V2),
                         [](const auto& info) {
                             return "V" + std::to_string(int(info.param));
                         });

TEST(CGroupHelpers, TicksToMicroseconds) {
    using cb::cgroup::priv::ticks_to_microseconds;
    EXPECT_EQ(1'000'000, ticks_to_microseconds(100, 100).count());
    EXPECT_EQ(1'000'000, ticks_to_microseconds(250, 250).count());
    EXPECT_EQ(1'000'000, ticks_to_microseconds(300, 300).count());
    EXPECT_EQ(1'000'000, ticks_to_microseconds(1200, 1200).count());
    EXPECT_EQ(500'000, ticks_to_microseconds(150, 300).count());
    EXPECT_EQ(0, ticks_to_microseconds(100, 0).count());
    EXPECT_EQ(0, ticks_to_microseconds(100, -1).count());
    EXPECT_EQ(20'000'000'000'000LL,
              ticks_to_microseconds(2'000'000'000ULL, 100).count());
    // Tick counts above UINT64_MAX / 1'000'000 take the overflow-safe path
    EXPECT_EQ(1'000'000'000'001'230'000LL,
              ticks_to_microseconds(100'000'000'000'123ULL, 100).count());
    EXPECT_EQ(333'333'333'333'336'666LL,
              ticks_to_microseconds(100'000'000'000'001ULL, 300).count());
}

TEST(CGroupHelpers, CalculateCpuQuotaPercent) {
    using cb::cgroup::priv::calculate_cpu_quota_percent;
    EXPECT_EQ(0, calculate_cpu_quota_percent(100'000, 0));
    EXPECT_EQ(250, calculate_cpu_quota_percent(250'000, 100'000));
    EXPECT_EQ(50, calculate_cpu_quota_percent(50'000, 100'000));
    // Exceeds signed 32-bit int max
    EXPECT_EQ(3'000'000'000ULL,
              calculate_cpu_quota_percent(30'000'000'000ULL, 1'000));
    // Exceeds UINT64_MAX / 100
    constexpr uint64_t huge_period = 1'000'000'000'000'000'000ULL;
    EXPECT_EQ(150,
              calculate_cpu_quota_percent(huge_period + (huge_period / 2),
                                          huge_period));
    // remainder * 100 overflows; the approximation must not round up to
    // the next whole percent (exact answer is 99)
    constexpr uint64_t odd_period = 10'000'000'000'000'000'099ULL;
    EXPECT_EQ(99, calculate_cpu_quota_percent(odd_period - 1, odd_period));
}

namespace {
/**
 * RAII wrapper for a uniquely named directory below the system temp
 * directory. The destructor restores owner permissions on the directory
 * (tests may revoke them) before removing it, so the directory is cleaned
 * up even if a test fails or throws part way through.
 */
class TempDirectory {
public:
    explicit TempDirectory(std::string_view prefix)
        : directory(std::filesystem::temp_directory_path() /
                    (std::string(prefix) + "_" + std::to_string(getpid()))) {
        remove();
        std::filesystem::create_directories(directory);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    ~TempDirectory() {
        remove();
    }

    const std::filesystem::path& path() const {
        return directory;
    }

private:
    /** Restore owner permissions and remove the directory, ignoring errors */
    void remove() noexcept {
        std::error_code ec;
        std::filesystem::permissions(directory,
                                     std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace,
                                     ec);
        std::filesystem::remove_all(directory, ec);
    }

    std::filesystem::path directory;
};
} // namespace

TEST(CGroupHelpers, FileExistsNoThrow) {
    using cb::cgroup::priv::file_exists;
    const auto existing = std::filesystem::path(SOURCE_ROOT) / "test" / "v2" /
                          "proc" / "mounts";
    EXPECT_TRUE(file_exists(existing));
    EXPECT_FALSE(file_exists(existing / "nonexistent_child"));

    if (geteuid() != 0) {
        TempDirectory tmp_dir("cgroup_exists_test");
        std::filesystem::permissions(tmp_dir.path(),
                                     std::filesystem::perms::none,
                                     std::filesystem::perm_options::replace);
        EXPECT_NO_THROW(
                EXPECT_FALSE(file_exists(tmp_dir.path() / "blocked_file")));
    }
}

namespace {
/**
 * A temporary directory used as the root of a mocked cgroup filesystem
 * (proc/mounts, proc/<pid>/cgroup and the cgroup hierarchy itself).
 */
class TempCgroupRoot : public TempDirectory {
public:
    explicit TempCgroupRoot(std::string_view suffix)
        : TempDirectory("cgroup_test_" + std::string(suffix)) {
    }

    /**
     * Create (or overwrite) a file below the root with the given content.
     *
     * @param rel_path The path of the file relative to the root
     * @param content The content to write
     * @throws std::runtime_error if the file could not be written
     */
    void write_file(const std::filesystem::path& rel_path,
                    std::string_view content) const {
        const auto full = path() / rel_path;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream out(full);
        out << content;
        out.close();
        if (!out) {
            throw std::runtime_error("Failed to write " +
                                     full.generic_string());
        }
    }

    /**
     * Create a ControlGroup instance for pid 42 using the mocked root.
     *
     * @param used_bfs Set to true if the BFS fallback was used to locate
     *                 the cgroup directory
     * @return The ControlGroup instance
     */
    std::unique_ptr<ControlGroup> make_control_group(bool& used_bfs) const {
        used_bfs = false;
        ControlGroup::setTraceCallback([&used_bfs](std::string_view msg) {
            if (msg.find("Try to locate my pid") != std::string_view::npos) {
                used_bfs = true;
            }
        });
        auto ret = cb::cgroup::priv::make_control_group(path().generic_string(),
                                                        pid_t{42});
        ControlGroup::setTraceCallback({});
        return ret;
    }
};
} // namespace

TEST(ProcCgroupFastPath, V2DirectLookupAvoidsBfs) {
    TempCgroupRoot mock("v2_fast");
    mock.write_file("proc/mounts", "cgroup2 /sys/fs/cgroup cgroup2 rw 0 0\n");
    mock.write_file("proc/42/cgroup", "0::/nested/service.slice\n");
    mock.write_file("sys/fs/cgroup/nested/service.slice/cgroup.procs",
                    "10\n42\n99\n");
    mock.write_file("sys/fs/cgroup/nested/service.slice/memory.max",
                    "1048576\n");

    bool used_bfs = false;
    auto cg = mock.make_control_group(used_bfs);

    EXPECT_FALSE(used_bfs);
    EXPECT_EQ(ControlGroup::Version::V2, cg->get_version());
    EXPECT_EQ(1048576, cg->get_max_memory());
}

TEST(ProcCgroupFastPath, V2OverlayMissFallsBackToBfs) {
    TempCgroupRoot mock("v2_fallback");
    mock.write_file("proc/mounts", "cgroup2 /sys/fs/cgroup cgroup2 rw 0 0\n");
    mock.write_file("proc/42/cgroup", "0::/docker/nonexistent_overlay\n");
    mock.write_file("sys/fs/cgroup/cgroup.procs", "42\n");
    mock.write_file("sys/fs/cgroup/memory.max", "2097152\n");

    bool used_bfs = false;
    auto cg = mock.make_control_group(used_bfs);

    EXPECT_TRUE(used_bfs);
    EXPECT_EQ(ControlGroup::Version::V2, cg->get_version());
    EXPECT_EQ(2097152, cg->get_max_memory());
}

TEST(ProcCgroupFastPath, V1DirectLookupAvoidsBfs) {
    TempCgroupRoot mock("v1_fast");
    mock.write_file("proc/mounts",
                    "cgroup /sys/fs/cgroup/memory cgroup rw,memory 0 0\n"
                    "cgroup /sys/fs/cgroup/cpu cgroup rw,cpu,cpuacct 0 0\n");
    mock.write_file("proc/42/cgroup",
                    "4:memory:/nested/mem\n"
                    "5:cpu,cpuacct:/nested/cpu\n");
    mock.write_file("sys/fs/cgroup/memory/nested/mem/cgroup.procs", "42\n");
    mock.write_file("sys/fs/cgroup/memory/nested/mem/memory.limit_in_bytes",
                    "4194304\n");
    mock.write_file("sys/fs/cgroup/cpu/nested/cpu/cgroup.procs", "42\n");
    mock.write_file("sys/fs/cgroup/cpu/nested/cpu/cpu.cfs_period_us",
                    "100000\n");
    mock.write_file("sys/fs/cgroup/cpu/nested/cpu/cpu.cfs_quota_us",
                    "150000\n");

    bool used_bfs = false;
    auto cg = mock.make_control_group(used_bfs);

    EXPECT_FALSE(used_bfs);
    EXPECT_EQ(ControlGroup::Version::V1, cg->get_version());
    EXPECT_EQ(4194304, cg->get_max_memory());
    EXPECT_EQ(150, cg->get_available_cpu());
}

TEST(ProcCgroupFastPath, V1OverlayMissFallsBackToBfs) {
    TempCgroupRoot mock("v1_fallback");
    mock.write_file("proc/mounts",
                    "cgroup /sys/fs/cgroup/memory cgroup rw,memory 0 0\n");
    // The path reported in /proc/<pid>/cgroup doesn't exist below the
    // mount point (e.g. a container without a cgroup namespace)
    mock.write_file("proc/42/cgroup", "4:memory:/docker/nonexistent\n");
    mock.write_file("sys/fs/cgroup/memory/cgroup.procs", "42\n");
    mock.write_file("sys/fs/cgroup/memory/memory.limit_in_bytes", "8388608\n");

    bool used_bfs = false;
    auto cg = mock.make_control_group(used_bfs);

    EXPECT_TRUE(used_bfs);
    EXPECT_EQ(ControlGroup::Version::V1, cg->get_version());
    EXPECT_EQ(8388608, cg->get_max_memory());
}
