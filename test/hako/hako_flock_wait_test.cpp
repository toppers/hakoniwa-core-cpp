#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "utils/hako_share/impl/hako_flock.hpp"
#include "utils/hako_share/impl/hako_flock_wait.hpp"
#include "utils/hako_share/impl/hako_mmap.hpp"
#include "utils/hako_share/hako_sem_flock.hpp"
#include "utils/hako_share/hako_master_lock.hpp"
#include "utils/hako_share/hako_shared_memory_factory.hpp"
#include "config/hako_config.hpp"

namespace {

/* cpp_core_config.json holds UTF-8. generic_string() would use the ANSI code
 * page on Windows, so copy the UTF-8 bytes instead. This works whether
 * generic_u8string() returns std::string (C++17) or std::u8string (C++20). */
std::string utf8_string(const std::filesystem::path& path)
{
    const auto u8 = path.generic_u8string();
    return std::string(u8.begin(), u8.end());
}

/* The Japanese directory names from issue #72 (U+7BB1 U+5EAD ... /
 * U+5171 U+6709 ...). Written with universal character names, and this file
 * stays ASCII, so the result does not depend on the source encoding the
 * compiler assumes (cp932 on Japanese Windows). */
std::filesystem::path japanese_runtime_subdir()
{
    return std::filesystem::path(u8"\u7BB1\u5EAD\u30C6\u30B9\u30C8") /
           std::filesystem::path(u8"\u5171\u6709\u30E1\u30E2\u30EA");
}

class FlockFile {
public:
    FlockFile()
    {
        static std::atomic<unsigned int> sequence{0};
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("hako-flock-wait-" + std::to_string(timestamp) + "-" +
                 std::to_string(++sequence) + ".bin");
        std::string path_string = path_.string();
        first_ = hako_flock_create(path_string);
        second_ = hako_flock_open(path_string);
    }

    ~FlockFile()
    {
        if (second_ != nullptr) {
            hako_flock_destroy(second_);
        }
        if (first_ != nullptr) {
            hako_flock_destroy(first_);
        }
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    HakoFlockObjectType* first() const { return first_; }
    HakoFlockObjectType* second() const { return second_; }

private:
    std::filesystem::path path_;
    HakoFlockObjectType* first_ = nullptr;
    HakoFlockObjectType* second_ = nullptr;
};

class MmapConfigDirectory {
public:
    MmapConfigDirectory()
    {
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        directory_ = std::filesystem::temp_directory_path() /
                     ("hako-flock-sem-" + std::to_string(timestamp));
        std::filesystem::create_directories(directory_);
        config_path_ = directory_ / "cpp_core_config.json";
        std::ofstream config(config_path_);
        config << "{\n"
               << "  \"shm_type\": \"mmap\",\n"
               << "  \"core_mmap_path\": \"" << utf8_string(directory_) << "\"\n"
               << "}\n";
        const char* previous = std::getenv("HAKO_CONFIG_PATH");
        had_previous_ = previous != nullptr;
        if (had_previous_) {
            previous_ = previous;
        }
#ifdef _WIN32
        _putenv_s("HAKO_CONFIG_PATH", config_path_.string().c_str());
#else
        setenv("HAKO_CONFIG_PATH", config_path_.string().c_str(), 1);
#endif
    }

    const std::filesystem::path& directory() const { return directory_; }
    const std::filesystem::path& config_path() const { return config_path_; }

    void set_runtime_path(const std::filesystem::path& path)
    {
        set_runtime_path_utf8(utf8_string(path));
    }

    void set_runtime_path_utf8(const std::string& path)
    {
        std::ofstream config(config_path_);
        config << "{\"shm_type\":\"mmap\",\"core_mmap_path\":\""
               << path << "\"}";
    }

    ~MmapConfigDirectory()
    {
#ifdef _WIN32
        _putenv_s("HAKO_CONFIG_PATH", had_previous_ ? previous_.c_str() : "");
#else
        if (had_previous_) {
            setenv("HAKO_CONFIG_PATH", previous_.c_str(), 1);
        }
        else {
            unsetenv("HAKO_CONFIG_PATH");
        }
#endif
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
    }

private:
    std::filesystem::path directory_;
    std::filesystem::path config_path_;
    bool had_previous_ = false;
    std::string previous_;
};

/* Names the same directory with a path of exactly `length` UTF-8 bytes, by
 * appending "/." components, so no deep directory tree is needed. This is a
 * string because std::filesystem::path may collapse repeated separators. */
std::string padded_path(const std::filesystem::path& directory, size_t length)
{
    std::string path = utf8_string(directory);
    if ((length - path.size()) % 2 != 0) {
        path += "/";
    }
    while (path.size() < length) {
        path += "/.";
    }
    return path;
}

/* The mmap file path used to be built in a char[4096]. With this key and a
 * 4085-byte core_mmap_path, "<path>/mmap-0x12345678.bin" was cut after 4095
 * bytes to "<path>/mmap-0x12", which is still a valid path on Linux. */
constexpr int32_t LONG_PATH_KEY = 0x12345678;
constexpr size_t LONG_PATH_LENGTH = 4085;
const char* const LONG_PATH_FILE = "mmap-0x12345678.bin";
const char* const LONG_PATH_TRUNCATED_FILE = "mmap-0x12";

} // namespace

TEST(HakoFlockWaitTest, ExistingCallersRemainBlockingModeByDefault)
{
    EXPECT_FALSE(hako_flock_wait_is_enabled());
}

TEST(HakoFlockWaitTest, AcquiresImmediatelyWhenFileIsUnlocked)
{
    FlockFile file;
    ASSERT_NE(file.first(), nullptr);

    volatile sig_atomic_t interrupted = 0;
    HakoFlockWaitScope scope({1000, &interrupted});
    EXPECT_NO_THROW(hako_flock_acquire(file.first()));
    EXPECT_EQ(file.first()->lock_count, 1);
    hako_flock_release(file.first());
}

TEST(HakoFlockWaitTest, GrowingLockedFileDoesNotChangeWindowsUnlockRange)
{
    FlockFile file;
    ASSERT_NE(file.first(), nullptr);
    ASSERT_NE(file.second(), nullptr);

    const uint64_t original_size = hako_flock_size(file.first());
    const unsigned char metadata[48]{};
    hako_flock_acquire(file.first());
    ASSERT_TRUE(hako_flock_write_bytes(
        file.first(), original_size, metadata, sizeof(metadata)));
    EXPECT_NO_THROW(hako_flock_release(file.first()));

    volatile sig_atomic_t interrupted = 0;
    HakoFlockWaitScope scope({1000, &interrupted});
    EXPECT_NO_THROW(hako_flock_acquire(file.second()));
    EXPECT_NO_THROW(hako_flock_release(file.second()));
}

TEST(HakoFlockWaitTest, TimesOutWithoutClaimingHeldFileLock)
{
    FlockFile file;
    ASSERT_NE(file.first(), nullptr);
    ASSERT_NE(file.second(), nullptr);
    hako_flock_acquire(file.first());

    volatile sig_atomic_t interrupted = 0;
    const auto started = std::chrono::steady_clock::now();
    {
        HakoFlockWaitScope scope({80, &interrupted});
        try {
            hako_flock_acquire(file.second());
            FAIL() << "Expected a bounded file-lock timeout";
        }
        catch (const HakoFlockWaitError& e) {
            EXPECT_EQ(e.type(), HakoFlockWaitErrorType::Timeout);
        }
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    EXPECT_GE(elapsed_ms, 60);
    EXPECT_LT(elapsed_ms, 1000);
    EXPECT_EQ(file.second()->lock_count, 0);
    hako_flock_release(file.first());
}

TEST(HakoFlockWaitTest, InterruptsWithoutClaimingHeldFileLock)
{
    FlockFile file;
    ASSERT_NE(file.first(), nullptr);
    ASSERT_NE(file.second(), nullptr);
    hako_flock_acquire(file.first());

    volatile sig_atomic_t interrupted = SIGTERM;
    HakoFlockWaitScope scope({1000, &interrupted});
    try {
        hako_flock_acquire(file.second());
        FAIL() << "Expected an interrupted file-lock wait";
    }
    catch (const HakoFlockWaitError& e) {
        EXPECT_EQ(e.type(), HakoFlockWaitErrorType::Interrupted);
    }
    EXPECT_EQ(file.second()->lock_count, 0);
    hako_flock_release(file.first());
}

TEST(HakoFlockWaitTest, TimesOutWhileLogicalMasterLockIsUnavailable)
{
    MmapConfigDirectory config;
    constexpr int32_t sem_id = 0x00FF;
    ASSERT_GE(hako::utils::sem::flock::create(sem_id), 0);
    hako::utils::sem::flock::master_lock(sem_id);

    volatile sig_atomic_t interrupted = 0;
    {
        HakoFlockWaitScope scope({80, &interrupted});
        try {
            hako::utils::sem::flock::master_lock(sem_id);
            FAIL() << "Expected a bounded logical master-lock timeout";
        }
        catch (const HakoFlockWaitError& e) {
            EXPECT_EQ(e.type(), HakoFlockWaitErrorType::Timeout);
        }
    }

    hako::utils::sem::flock::master_unlock(sem_id);
    {
        HakoFlockWaitScope scope({1000, &interrupted});
        EXPECT_NO_THROW(hako::utils::sem::flock::master_lock(sem_id));
        hako::utils::sem::flock::master_unlock(sem_id);
    }
    hako::utils::sem::flock::destroy(sem_id);
}

TEST(HakoFlockWaitTest, MasterLockMetadataTracksNormalAcquireAndRelease)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    constexpr int32_t sem_id = 0x00FF;
    ASSERT_GE(create(sem_id), 0);
    auto value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok);
    EXPECT_EQ(value.state, MasterLockState::Unlocked);

    master_lock(sem_id);
    value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok);
    EXPECT_EQ(value.state, MasterLockState::Locked);
    EXPECT_GT(value.owner_pid, 0);

    master_unlock(sem_id);
    value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok);
    EXPECT_EQ(value.state, MasterLockState::Unlocked);
    EXPECT_EQ(value.owner_pid, 0);
    destroy(sem_id);
}

TEST(HakoFlockWaitTest, MissingFlockFileIsReportedAsOkAbsent)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    auto value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok);
    EXPECT_EQ(value.state, MasterLockState::Absent);
    EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::None);
    EXPECT_STREQ(master_lock_state_name(value.state), "ABSENT");

    value = inspect_master_lock(100, true);
    EXPECT_EQ(value.health, MasterLockHealth::Ok);
    EXPECT_EQ(value.state, MasterLockState::Absent);
    EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::None);
    EXPECT_EQ(value.counter, -1);
    EXPECT_EQ(value.owner_pid, 0);
    EXPECT_FALSE(std::filesystem::exists(config.directory() / "flock.bin"));
}

namespace {
void expect_unknown_system_inspection()
{
    using namespace hako::utils::sem::flock;
    for (bool force_wait : {false, true}) {
        const auto value = inspect_master_lock(100, force_wait);
        EXPECT_EQ(value.health, MasterLockHealth::Unknown);
        EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::System);
        EXPECT_NE(value.state, MasterLockState::Absent);
    }
}
} // namespace

TEST(HakoFlockWaitTest, MissingRuntimeDirectoryIsNotAbsent)
{
    MmapConfigDirectory config;
    config.set_runtime_path(config.directory() / "missing");
    expect_unknown_system_inspection();
}

TEST(HakoFlockWaitTest, NonDirectoryRuntimePathIsNotAbsent)
{
    MmapConfigDirectory config;
    const auto file = config.directory() / "not-a-directory";
    std::ofstream(file).close();
    config.set_runtime_path(file);
    expect_unknown_system_inspection();
}

TEST(HakoFlockWaitTest, MissingConfigurationIsNotAbsent)
{
    MmapConfigDirectory config;
    ASSERT_TRUE(std::filesystem::remove(config.config_path()));
    expect_unknown_system_inspection();
}

TEST(HakoFlockWaitTest, InvalidConfigurationIsNotAbsent)
{
    MmapConfigDirectory config;
    std::ofstream(config.config_path()) << "{invalid";
    expect_unknown_system_inspection();
    std::ofstream(config.config_path()) << "{\"shm_type\":\"shm\"}";
    expect_unknown_system_inspection();
}

TEST(HakoFlockWaitTest, DirectoryInPlaceOfFlockIsNotAbsent)
{
    MmapConfigDirectory config;
    ASSERT_TRUE(std::filesystem::create_directory(config.directory() / "flock.bin"));
    expect_unknown_system_inspection();
}

TEST(HakoFlockWaitTest, DanglingFlockSymlinkIsNotAbsent)
{
    MmapConfigDirectory config;
    std::error_code error;
    std::filesystem::create_symlink(
        config.directory() / "missing", config.directory() / "flock.bin", error);
    if (error) {
        GTEST_SKIP() << "symlink creation unavailable: " << error.message();
    }
    expect_unknown_system_inspection();
}

TEST(HakoFlockWaitTest, ExistingCorruptFlockIsNotAbsent)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    std::ofstream(config.directory() / "flock.bin").close();
    for (bool force_wait : {false, true}) {
        const auto value = inspect_master_lock(100, force_wait);
        EXPECT_EQ(value.health, MasterLockHealth::Unknown);
        EXPECT_NE(value.state, MasterLockState::Absent);
        EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::Corrupt);
    }
}

TEST(HakoFlockWaitTest, LeftoverRuntimeFileWithoutFlockIsNotAbsent)
{
    using namespace hako::utils::sem::flock;
    for (const char* name : {"mmap-0xff.bin", "mmap-0x1A.bin", "pdu_init.lock", "pro_init.lock"}) {
        MmapConfigDirectory config;
        std::ofstream(config.directory() / name).close();
        for (bool force_wait : {false, true}) {
            const auto value = inspect_master_lock(100, force_wait);
            EXPECT_EQ(value.health, MasterLockHealth::Unknown) << name;
            EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::System) << name;
            EXPECT_NE(value.state, MasterLockState::Absent) << name;
            EXPECT_NE(value.reason.find(name), std::string::npos) << value.reason;
        }
    }
}

TEST(HakoFlockWaitTest, UnrelatedFilesWithoutFlockAreStillAbsent)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    for (const char* name : {"mmap-0x.bin", "mmap-0xzz.bin", "mmap-0xff.bin.bak", "other.bin"}) {
        std::ofstream(config.directory() / name).close();
    }
    const auto value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok);
    EXPECT_EQ(value.state, MasterLockState::Absent);
}

#ifndef _WIN32
/* POSIX lets flock.bin be unlinked while a live master still holds the lock
 * on it. Inspection must not then report a clean runtime directory. */
TEST(HakoFlockWaitTest, LiveMasterWithDeletedFlockIsNotAbsent)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    constexpr int32_t sem_id = 0x00FF;
    ASSERT_GE(create(sem_id), 0);
    std::ofstream(config.directory() / "mmap-0xff.bin").close();
    master_lock(sem_id);
    ASSERT_TRUE(std::filesystem::remove(config.directory() / "flock.bin"));
    const auto value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Unknown);
    EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::System);
    EXPECT_NE(value.state, MasterLockState::Absent);
    master_unlock(sem_id);
    destroy(sem_id);
}

TEST(HakoFlockWaitTest, UnreadableRuntimeDirectoryIsNotAbsent)
{
    if (geteuid() == 0) {
        GTEST_SKIP() << "directory permissions do not apply to root";
    }
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    const auto runtime = config.directory() / "runtime";
    ASSERT_TRUE(std::filesystem::create_directory(runtime));
    /* Search-only: flock.bin lookups work, enumeration does not. */
    std::filesystem::permissions(runtime, std::filesystem::perms::owner_exec);
    config.set_runtime_path(runtime);
    const auto value = inspect_master_lock(100, false);
    std::filesystem::permissions(runtime, std::filesystem::perms::owner_all);
    EXPECT_EQ(value.health, MasterLockHealth::Unknown);
    EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::System);
    EXPECT_NE(value.state, MasterLockState::Absent);
}
#endif

/* Issue #72: core_mmap_path with non-ASCII (Japanese) characters. */
TEST(HakoFlockWaitTest, MasterLockWorksUnderNonAsciiRuntimePath)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    const auto runtime = config.directory() / japanese_runtime_subdir();
    ASSERT_TRUE(std::filesystem::create_directories(runtime));
    config.set_runtime_path(runtime);

    constexpr int32_t sem_id = 0x00FF;
    ASSERT_GE(create(sem_id), 0);
    /* The lock file must be in the configured directory, not at a path
     * decoded in some other code page. */
    EXPECT_TRUE(std::filesystem::exists(runtime / "flock.bin"));

    auto value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok) << value.reason;
    EXPECT_EQ(value.state, MasterLockState::Unlocked);

    master_lock(sem_id);
    value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok) << value.reason;
    EXPECT_EQ(value.state, MasterLockState::Locked);
    master_unlock(sem_id);
    destroy(sem_id);
}

TEST(HakoFlockWaitTest, MissingFlockUnderNonAsciiRuntimePathIsAbsent)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    const auto runtime = config.directory() / japanese_runtime_subdir();
    ASSERT_TRUE(std::filesystem::create_directories(runtime));
    config.set_runtime_path(runtime);
    for (bool force_wait : {false, true}) {
        const auto value = inspect_master_lock(100, force_wait);
        EXPECT_EQ(value.health, MasterLockHealth::Ok) << value.reason;
        EXPECT_EQ(value.state, MasterLockState::Absent);
    }
}

TEST(HakoFlockWaitTest, LeftoverRuntimeFileUnderNonAsciiRuntimePathIsReported)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    const auto runtime = config.directory() / japanese_runtime_subdir();
    ASSERT_TRUE(std::filesystem::create_directories(runtime));
    config.set_runtime_path(runtime);
    std::ofstream(runtime / "mmap-0xff.bin").close();
    const auto value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Unknown);
    EXPECT_EQ(value.unknown_cause, MasterLockUnknownCause::System);
    EXPECT_NE(value.reason.find("mmap-0xff.bin"), std::string::npos) << value.reason;
}

/* Runtime file names are ASCII. A non-ASCII file a user left in the
 * directory is unrelated and must not make the directory look unclean. */
TEST(HakoFlockWaitTest, UnrelatedNonAsciiFileWithoutFlockIsStillAbsent)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    std::ofstream(config.directory() / std::filesystem::path(u8"\u30E1\u30E2.txt")).close();
    const auto value = inspect_master_lock(100, false);
    EXPECT_EQ(value.health, MasterLockHealth::Ok) << value.reason;
    EXPECT_EQ(value.state, MasterLockState::Absent);
}

TEST(HakoFlockWaitTest, MmapCreateAndOpenUnderNonAsciiPath)
{
    MmapConfigDirectory config;
    const auto runtime = config.directory() / japanese_runtime_subdir();
    ASSERT_TRUE(std::filesystem::create_directories(runtime));
    const auto file = runtime / "mmap-0xff.bin";
    std::string filepath = utf8_string(file);

    HakoMmapObjectType* created = hako_mmap_create(filepath, 4096);
    ASSERT_NE(created, nullptr);
    ASSERT_NE(created->mmap_addr, nullptr);
    EXPECT_TRUE(std::filesystem::exists(file));
    static_cast<char*>(created->mmap_addr)[0] = 'h';

    HakoMmapObjectType* opened = hako_mmap_open(filepath);
    ASSERT_NE(opened, nullptr);
    ASSERT_NE(opened->mmap_addr, nullptr);
    EXPECT_EQ(static_cast<char*>(opened->mmap_addr)[0], 'h');
    hako_mmap_close(opened);
    hako_mmap_close(created);
}

/* The old Windows conversion copied the path into a fixed 4096-character
 * buffer without a bounds check. A long path must fail, not crash. */
TEST(HakoFlockWaitTest, OverlongPathFailsWithoutCrashing)
{
    MmapConfigDirectory config;
    const std::string base =
        utf8_string(config.directory()) + "/" + std::string(5000, 'a');
    std::string flock_path = base + "/flock.bin";
    HakoFlockOpenError error = HakoFlockOpenError::None;
    EXPECT_EQ(hako_flock_open(flock_path, &error), nullptr);
    EXPECT_EQ(error, HakoFlockOpenError::System);
    EXPECT_EQ(hako_flock_create(flock_path), nullptr);
    std::string mmap_path = base + "/mmap-0xff.bin";
    EXPECT_EQ(hako_mmap_create(mmap_path, 4096), nullptr);
}

/* Whether the OS accepts the long path depends on the platform. Either way,
 * the mmap file must have its full name, never a truncated one. */
TEST(HakoFlockWaitTest, OverlongRuntimePathDoesNotCreateTruncatedMmapFile)
{
    MmapConfigDirectory config;
    const std::string runtime = padded_path(config.directory(), LONG_PATH_LENGTH);
    ASSERT_EQ(runtime.size(), LONG_PATH_LENGTH);
    config.set_runtime_path_utf8(runtime);

    auto shm = hako::utils::hako_shared_memory_create("mmap");
    ASSERT_NE(shm, nullptr);
    const int32_t result = shm->create_memory(LONG_PATH_KEY, 1024);
#ifdef __linux__
    EXPECT_EQ(result, -1); /* longer than PATH_MAX */
#endif
    EXPECT_EQ(result == 0,
              std::filesystem::exists(config.directory() / LONG_PATH_FILE));
    for (const auto& entry : std::filesystem::directory_iterator(config.directory())) {
        const std::string name = utf8_string(entry.path().filename());
        if (name.compare(0, 4, "mmap") == 0) {
            EXPECT_EQ(name, LONG_PATH_FILE);
        }
    }
    if (result == 0) {
        shm->destroy_memory(LONG_PATH_KEY);
    }
}

/* A valid segment under the truncated name belongs to something else, so
 * loading the key must fail instead of returning that memory. */
TEST(HakoFlockWaitTest, OverlongRuntimePathDoesNotLoadTruncatedMmapFile)
{
    MmapConfigDirectory config;
    const auto segment = config.directory() / LONG_PATH_FILE;
    const auto truncated = config.directory() / LONG_PATH_TRUNCATED_FILE;

    auto creator = hako::utils::hako_shared_memory_create("mmap");
    ASSERT_NE(creator, nullptr);
    ASSERT_EQ(creator->create_memory(LONG_PATH_KEY, 1024), 0);
    ASSERT_TRUE(std::filesystem::exists(segment));
    auto loader = hako::utils::hako_shared_memory_create("mmap");
    ASSERT_NE(loader, nullptr);
    EXPECT_NE(loader->load_memory(LONG_PATH_KEY, 1024), nullptr);
    loader->destroy_memory(LONG_PATH_KEY);
    creator->destroy_memory(LONG_PATH_KEY);
    std::filesystem::rename(segment, truncated);

    config.set_runtime_path_utf8(padded_path(config.directory(), LONG_PATH_LENGTH));
    auto shm = hako::utils::hako_shared_memory_create("mmap");
    ASSERT_NE(shm, nullptr);
    EXPECT_EQ(shm->load_memory(LONG_PATH_KEY, 1024), nullptr);
}

#ifdef _WIN32
/* Windows paths are UTF-16, so bytes that are not valid UTF-8 cannot name a
 * file. They must fail the call, not open or create some other file. */
TEST(HakoFlockWaitTest, InvalidUtf8PathIsRejectedOnWindows)
{
    MmapConfigDirectory config;
    const std::string directory = utf8_string(config.directory());
    std::string flock_path = directory + "/\xE7\xAE.lock"; /* truncated sequence */
    HakoFlockOpenError error = HakoFlockOpenError::None;
    EXPECT_EQ(hako_flock_open(flock_path, &error), nullptr);
    EXPECT_EQ(error, HakoFlockOpenError::System);
    EXPECT_EQ(hako_flock_create(flock_path), nullptr);
    std::string mmap_path = directory + "/\xFF.bin";
    EXPECT_EQ(hako_mmap_create(mmap_path, 4096), nullptr);

    /* Nothing but the config file may have been created. */
    size_t entries = 0;
    for (const auto& entry : std::filesystem::directory_iterator(config.directory())) {
        (void)entry;
        ++entries;
    }
    EXPECT_EQ(entries, 1u);
}
#endif

/* The OS calls take filepath.c_str(), which stops at the first NUL. A path
 * with an embedded NUL must be rejected, not cut short so that it opens,
 * resizes or creates the shorter path. */
TEST(HakoFlockWaitTest, EmbeddedNulPathIsRejected)
{
    MmapConfigDirectory config;
    const std::string directory = utf8_string(config.directory());
    const auto existing = config.directory() / "target.bin";
    std::ofstream(existing) << "keep";
    const std::string nul(1, '\0');
    std::string existing_with_nul = directory + "/target.bin" + nul + "x";
    std::string new_with_nul = directory + "/created.bin" + nul + "x";

    HakoFlockOpenError error = HakoFlockOpenError::None;
    EXPECT_EQ(hako_flock_open(existing_with_nul, &error), nullptr);
    EXPECT_EQ(error, HakoFlockOpenError::System);
    EXPECT_EQ(hako_flock_open(existing_with_nul), nullptr);
    EXPECT_EQ(hako_flock_create(existing_with_nul), nullptr);
    EXPECT_EQ(hako_flock_create(new_with_nul), nullptr);
    EXPECT_EQ(hako_mmap_open(existing_with_nul), nullptr);
    EXPECT_EQ(hako_mmap_create(existing_with_nul, 4096), nullptr);
    EXPECT_EQ(hako_mmap_create(new_with_nul, 4096), nullptr);

    /* The existing file is untouched and nothing new was created. */
    std::ifstream in(existing);
    const std::string content((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    EXPECT_EQ(content, "keep");
    EXPECT_FALSE(std::filesystem::exists(config.directory() / "created.bin"));
}

TEST(HakoFlockWaitTest, CleanMasterStartResetsStaleAssetSemaphore)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    constexpr int32_t sem_id = HAKO_SHARED_MEMORY_ID_0;
    ASSERT_GE(create(sem_id), 0);
    asset_up(sem_id, 0);
    ASSERT_GE(create(sem_id), 0);
    volatile sig_atomic_t interrupted = 0;
    HakoFlockWaitScope scope({80, &interrupted});
    EXPECT_THROW(asset_down(sem_id, 0), HakoFlockWaitError);
    destroy(sem_id);
}

TEST(HakoFlockWaitTest, SecondaryMemoryCreateDoesNotResetAssetSemaphore)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    ASSERT_GE(create(HAKO_SHARED_MEMORY_ID_0), 0);
    asset_up(HAKO_SHARED_MEMORY_ID_0, 0);
    ASSERT_GE(create(HAKO_SHARED_MEMORY_ID_1), 0);
    volatile sig_atomic_t interrupted = 0;
    HakoFlockWaitScope scope({100, &interrupted});
    EXPECT_NO_THROW(asset_down(HAKO_SHARED_MEMORY_ID_1, 0));
    destroy(HAKO_SHARED_MEMORY_ID_1);
}

TEST(HakoFlockWaitTest, LockedMasterDoesNotResetAssetSemaphore)
{
    using namespace hako::utils::sem::flock;
    MmapConfigDirectory config;
    constexpr int32_t sem_id = HAKO_SHARED_MEMORY_ID_0;
    ASSERT_GE(create(sem_id), 0);
    asset_up(sem_id, 0);
    master_lock(sem_id);
    ASSERT_GE(create(sem_id), 0);
    master_unlock(sem_id);
    volatile sig_atomic_t interrupted = 0;
    HakoFlockWaitScope scope({100, &interrupted});
    EXPECT_NO_THROW(asset_down(sem_id, 0));
    destroy(sem_id);
}
