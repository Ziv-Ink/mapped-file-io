//region Platform guards and headers
static_assert(sizeof(void *) == 8, "This implementation requires 64-bit POSIX");
#if defined(_WIN32)
#error "The POSIX backend requires a POSIX target"
#endif
#if defined(_FILE_OFFSET_BITS) && _FILE_OFFSET_BITS != 64
#error "64-bit file offsets required"
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csetjmp>
#include <cstddef>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <queue>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#endif
#ifdef __linux__
#include <dlfcn.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/syscall.h>
#endif

static_assert(std::numeric_limits<off_t>::digits >= 63, "64-bit file offsets required");

#include "mapped_file_io.hpp"
#ifdef MAPPED_FILE_IO_TEST_INTERCEPT
#include MAPPED_FILE_IO_TEST_INTERCEPT
#endif

namespace mapped_file_io {

using detail::as_error_code;
using detail::ReadJob;

namespace testing {
#ifdef MAPPED_FILE_IO_TEST_WORKER_LAUNCH
void before_worker_launch(std::size_t index);
#endif
#ifdef MAPPED_FILE_IO_TEST_ATOMIC_HOOKS
int atomic_checkpoint(std::size_t index, bool stored) noexcept;
#endif
#ifdef MAPPED_FILE_IO_TEST_MAPPED_HOOK
void before_access() noexcept;
void after_fault() noexcept;
#endif
#ifdef MAPPED_FILE_IO_TEST_BACKUP_RENAME
bool skip_backup_rename() noexcept;
#endif
#ifdef MAPPED_FILE_IO_TEST_BACKUP_PUBLICATION_GATE
void backup_publication_gate();
#endif
} // namespace testing

//region Tuning

namespace {

namespace tuning {
inline constexpr std::size_t pool_capacity = 16;
static_assert(pool_capacity > 0);

inline constexpr std::size_t max_read_workers = 4;
// Small copy batches favor serial execution. Expensive independent callbacks can opt in earlier.
inline constexpr std::size_t min_parallel_read_jobs = 16;
inline constexpr std::size_t min_parallel_compute_jobs = 2;
static_assert(max_read_workers > 0 && min_parallel_compute_jobs >= 2 && min_parallel_read_jobs >= min_parallel_compute_jobs);

struct MappedReadTuning {
    static constexpr std::size_t checkpoint_slots = 32;
    static constexpr auto poll_interval = std::chrono::milliseconds(50);
    static constexpr auto stability_window = std::chrono::milliseconds(200);
    static constexpr auto recovery_budget = std::chrono::seconds(1);
};

// Preserve the existing staged-write cutoffs; mixed and overwrite work have separate thresholds.
inline constexpr std::size_t staged_workers = 4;
inline constexpr std::size_t parallel_mixed_bytes = 4 * 1024 * 1024;
inline constexpr std::size_t parallel_overwrite_bytes = 4 * 1024 * 1024;
inline constexpr std::size_t minimum_bytes_per_piece = 4096;
static_assert(staged_workers > 0);

struct WriteTuning {
    static constexpr std::size_t maximum_requests = 1'000'000;
    static constexpr std::size_t backup_copy_chunk_bytes = 256 * 1024;
    static constexpr std::size_t minimum_parallel_plan_requests = 8192;
    static constexpr int max_write_workers = 4; // Edit validation only.
};
inline constexpr std::size_t max_workers = std::max({
    max_read_workers, staged_workers, static_cast<std::size_t>(WriteTuning::max_write_workers)});
} // namespace tuning

using tuning::MappedReadTuning;
using tuning::WriteTuning;

} // namespace

//endregion Tuning
//region Mapped signal dispatcher

namespace {

struct MappedCheckpoint {
    sigjmp_buf jump;
    MappedFileBytes bytes;
};

struct MappedGuardSlot {
    std::atomic<pthread_t> owner{};
    std::atomic<MappedCheckpoint *> checkpoint{nullptr};
};

static_assert(std::atomic<pthread_t>::is_always_lock_free);
static_assert(std::atomic<MappedCheckpoint *>::is_always_lock_free);
constinit MappedGuardSlot mapped_slots[MappedReadTuning::checkpoint_slots];


bool mapped_address_error(const siginfo_t &info, [[maybe_unused]] const void *context) noexcept {
    if (info.si_code == BUS_ADRERR)
        return true;
#ifdef __APPLE__
    // Darwin can label a file page-in failure BUS_ADRALN. Check the saved
    // hardware exception before treating that ambiguous signal as recoverable.
    if (info.si_code != BUS_ADRALN || !context)
        return false;
    const auto machine = static_cast<const ucontext_t *>(context)->uc_mcontext;
    if (!machine)
        return false;
#if defined(__aarch64__)
    const auto esr = machine->__es.__esr;
    constexpr unsigned user_data_abort = 0x24;
    const auto fault_status = esr & 0x3fU;
    // DFSC 0x04 through 0x07 are translation faults at levels 0 through 3.
    return (esr >> 26) == user_data_abort && fault_status >= 0x04 && fault_status <= 0x07;
#elif defined(__x86_64__)
    constexpr unsigned page_fault_trap = 14;
    return machine->__es.__trapno == page_fault_trap;
#endif
#endif
    return false;
}

void mapped_sigbus(int signal, siginfo_t *info, void *context) noexcept {
    if (info && mapped_address_error(*info, context)) {
        const auto thread = ::pthread_self();
        const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr);
        for (auto &slot : mapped_slots) {
            if (slot.owner.load() != thread)
                continue;
            auto *const checkpoint = slot.checkpoint.load();
            if (checkpoint) {
                const auto start = reinterpret_cast<std::uintptr_t>(checkpoint->bytes.data());
                if (address >= start && address - start < checkpoint->bytes.size())
                    ::siglongjmp(checkpoint->jump, 1);
            }
            break;
        }
    }

    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    sigset_t mask;
    if (sigemptyset(&action.sa_mask) == 0 && sigemptyset(&mask) == 0 &&
        sigaddset(&mask, signal) == 0 && ::sigaction(signal, &action, nullptr) == 0 &&
        ::raise(signal) == 0)
        ::pthread_sigmask(SIG_UNBLOCK, &mask, nullptr);
    ::_exit(128 + signal);
}

struct GuardResult {
    std::error_code error;
    bool fault = false;
};

bool owner_guard_active_on_thread() noexcept {
    const auto thread = ::pthread_self();
    return std::ranges::any_of(mapped_slots, [thread](const MappedGuardSlot &slot) {
        return slot.owner.load() == thread;
    });
}

std::error_code ensure_owner_handler_installed() {
    static std::mutex mutex;
    static bool installed = false;
    const std::lock_guard lock(mutex);
    struct sigaction action{};
    if (installed) {
        if (::sigaction(SIGBUS, nullptr, &action) == -1)
            return {errno, std::generic_category()};
        return (action.sa_flags & SA_SIGINFO) && action.sa_sigaction == mapped_sigbus
            ? std::error_code{} : std::make_error_code(std::errc::operation_not_supported);
    }
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = mapped_sigbus;
    if (sigemptyset(&action.sa_mask) == -1 || ::sigaction(SIGBUS, &action, nullptr) == -1)
        return {errno, std::generic_category()};
    installed = true;
    return {};
}

std::error_code check_mapped_signal_mask() noexcept {
    sigset_t mask;
    if (const auto error = ::pthread_sigmask(SIG_SETMASK, nullptr, &mask))
        return {error, std::generic_category()};
    if (sigismember(&mask, SIGBUS) != 0)
        return std::make_error_code(std::errc::operation_not_permitted);
    return {};
}

GuardResult run_owner_checkpoint(MappedFileBytes full_view, void (*work)(void *) noexcept,
                                  void *context) noexcept {
    if (const auto error = check_mapped_signal_mask())
        return {error};
    if (owner_guard_active_on_thread())
        return {std::make_error_code(std::errc::operation_in_progress)};

    const auto thread = ::pthread_self();
    for (auto &slot : mapped_slots) {
        pthread_t empty{};
        if (!slot.owner.compare_exchange_strong(empty, thread))
            continue;
        MappedCheckpoint checkpoint{{}, full_view};
        bool fault;
        if (::sigsetjmp(checkpoint.jump, 1) == 0) {
            slot.checkpoint.store(&checkpoint);
            // A fault can jump over the callback's frames. The callback must
            // leave resources that require destruction in the caller's scope.
            work(context);
            fault = false;
        } else {
            fault = true;
        }
        slot.checkpoint.store(nullptr);
        slot.owner.store(pthread_t{});
        return {{}, fault};
    }
    return {std::make_error_code(std::errc::no_buffer_space)};
}

// One admission spans the kernel lock's entire lifetime. Independently loaded
// copies must not lock/unlock the same supplied OFD concurrently (including dup).
struct BorrowedAdmissions {
    using Identity = std::pair<std::uint64_t, std::uint64_t>;
    // Atomic wait keeps release nonthrowing, including across the C ABI.
    struct Mutex {
        std::atomic_flag held = ATOMIC_FLAG_INIT;
        void lock() noexcept {
            while (held.test_and_set(std::memory_order_acquire))
                held.wait(true, std::memory_order_relaxed);
        }
        void unlock() noexcept {
            held.clear(std::memory_order_release);
            held.notify_one();
        }
    } mutex;
    std::atomic<std::uint64_t> changed{0};
    // Keep capacity after release; only concurrent admissions require growth.
    std::vector<Identity> active;
};

BorrowedAdmissions &owner_borrowed_admissions() {
    static BorrowedAdmissions admissions;
    return admissions;
}

int acquire_owner_borrowed(std::uint64_t device, std::uint64_t inode, bool wait) noexcept {
    return as_error_code([&]() -> std::error_code {
        auto &admissions = owner_borrowed_admissions();
        const BorrowedAdmissions::Identity identity{device, inode};
        for (;;) {
            std::uint64_t observed;
            {
                const std::lock_guard lock(admissions.mutex);
                if (std::find(admissions.active.begin(), admissions.active.end(), identity) == admissions.active.end()) {
                    admissions.active.push_back(identity);
                    return {};
                }
                if (!wait)
                    return std::make_error_code(std::errc::resource_unavailable_try_again);
                observed = admissions.changed.load(std::memory_order_relaxed);
            }
            admissions.changed.wait(observed, std::memory_order_relaxed);
        }
    }).value();
}

void release_owner_borrowed(std::uint64_t device, std::uint64_t inode) noexcept {
    auto &admissions = owner_borrowed_admissions();
    {
        const std::lock_guard lock(admissions.mutex);
        const auto found = std::find(admissions.active.begin(), admissions.active.end(),
                                     BorrowedAdmissions::Identity{device, inode});
        if (found != admissions.active.end()) {
            *found = admissions.active.back();
            admissions.active.pop_back();
        }
        admissions.changed.fetch_add(1, std::memory_order_relaxed);
    }
    admissions.changed.notify_all();
}

#ifdef __linux__
// This plain C ABI is shared by independently loaded copies of the backend.
struct MappedDispatcher {
    std::uint32_t version;
    std::uint32_t size;
    int (*ensure_installed)();
    bool (*active_on_thread)() noexcept;
    int (*run)(const void *, std::size_t, void (*)(void *) noexcept, void *) noexcept;
    int (*acquire_borrowed)(std::uint64_t, std::uint64_t, bool) noexcept;
    void (*release_borrowed)(std::uint64_t, std::uint64_t) noexcept;
};

int run_dispatcher_checkpoint(const void *base, std::size_t size,
                              void (*work)(void *) noexcept, void *context) noexcept {
    const auto result = run_owner_checkpoint({static_cast<const std::byte *>(base), size}, work, context);
    if (result.error)
        return -result.error.value();
    return result.fault ? 1 : 0;
}
} // namespace

extern "C" [[gnu::visibility("protected")]] constinit const MappedDispatcher mapped_file_io_dispatcher_v1{
    2, sizeof(MappedDispatcher), [] { return ensure_owner_handler_installed().value(); },
    owner_guard_active_on_thread, run_dispatcher_checkpoint,
    acquire_owner_borrowed, release_owner_borrowed,
};

namespace {
// Keep the rendezvous name stable: older layouts must reject this version,
// rather than electing another owner with an independent admission registry.
constexpr char dispatcher_record[] = "MAPPED_FILE_IO_DISPATCHER_V1";
constexpr char dispatcher_symbol[] = "mapped_file_io_dispatcher_v1";
constinit std::atomic<const MappedDispatcher *> shared_dispatcher{nullptr};

// Called under the election lock. Keep each participant's return path and
// the owner's signal handler resident after the host releases its handles.
bool pin_dispatcher_image() noexcept {
    static bool pinned = false;
    if (pinned)
        return true;
    Dl_info self{}, executable{};
    if (!::dladdr(&mapped_file_io_dispatcher_v1, &self) || !self.dli_fname)
        return false;
    if (::dladdr(reinterpret_cast<void *>(::getauxval(AT_PHDR)), &executable) &&
        self.dli_fbase == executable.dli_fbase)
        return true;
    void *handle = ::dlopen(self.dli_fname, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
    if (!handle)
        return false;
    if (::dlsym(handle, dispatcher_symbol) != &mapped_file_io_dispatcher_v1) {
        ::dlclose(handle);
        return false;
    }
    pinned = true;
    return true;
}

const MappedDispatcher *resolve_dispatcher(std::string_view address) noexcept {
    std::uintptr_t value = 0;
    const char *end = address.data() + address.size();
    const auto parsed = std::from_chars(address.data(), end, value, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0)
        return nullptr;
    const auto *owner = reinterpret_cast<const MappedDispatcher *>(value);
    Dl_info image{};
    if (!::dladdr(owner, &image) || image.dli_saddr != owner || !image.dli_sname ||
        std::strcmp(image.dli_sname, dispatcher_symbol) != 0)
        return nullptr;
    if (owner->version != 2 || owner->size != sizeof(MappedDispatcher) ||
        !owner->ensure_installed || !owner->active_on_thread || !owner->run ||
        !owner->acquire_borrowed || !owner->release_borrowed)
        return nullptr;
    return owner;
}

std::error_code join_mapped_dispatcher() {
    // Each copy opens the same per-process inode independently. flock
    // serializes the first readers even across RTLD_LOCAL images.
    struct ElectionLock {
        int fd = ::open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
        ~ElectionLock() { if (fd >= 0) ::close(fd); }
    } lock;
    if (lock.fd < 0)
        return {errno, std::generic_category()};
    while (::flock(lock.fd, LOCK_EX) == -1) {
        if (errno != EINTR)
            return {errno, std::generic_category()};
    }
    if (const auto *bound = shared_dispatcher.load())
        return {bound->ensure_installed(), std::generic_category()};
    if (!pin_dispatcher_image())
        return std::make_error_code(std::errc::operation_not_supported);

    const auto prefix = std::to_string(::getpid()) + ":";
    const char *record = std::getenv(dispatcher_record);
    const MappedDispatcher *owner = &mapped_file_io_dispatcher_v1;
    if (record && std::string_view(record).starts_with(prefix)) {
        owner = resolve_dispatcher(std::string_view(record).substr(prefix.size()));
        if (!owner)
            return std::make_error_code(std::errc::operation_not_supported);
    } else {
        char address[2 * sizeof(std::uintptr_t)];
        const auto encoded = std::to_chars(std::begin(address), std::end(address),
                                           reinterpret_cast<std::uintptr_t>(owner), 16);
        if (encoded.ec != std::errc{})
            return std::make_error_code(encoded.ec);
        const auto registration = prefix + std::string(address, encoded.ptr);
        if (::setenv(dispatcher_record, registration.c_str(), 1) != 0)
            return {errno, std::generic_category()};
    }
    if (const int error = owner->ensure_installed())
        return {error, std::generic_category()};
    shared_dispatcher.store(owner);
    return {};
}
#endif

bool mapped_guard_active_on_thread() noexcept {
#ifdef __linux__
    const auto *dispatcher = shared_dispatcher.load();
    return dispatcher && dispatcher->active_on_thread();
#else
    return owner_guard_active_on_thread();
#endif
}

std::error_code ensure_mapped_handler_installed() {
#ifdef __linux__
    const auto *dispatcher = shared_dispatcher.load();
    if (!dispatcher)
        return join_mapped_dispatcher();
    return {dispatcher->ensure_installed(), std::generic_category()};
#else
    return ensure_owner_handler_installed();
#endif
}

// Join before waiting for a file lock: a previously unused image may have been
// called from another image's checkpoint. Election also serializes registry env access.
std::error_code check_cross_image_admission() {
#ifdef __linux__
    if (!shared_dispatcher.load()) {
        if (auto error = join_mapped_dispatcher()) return error;
    }
#endif
    return mapped_guard_active_on_thread()
        ? std::make_error_code(std::errc::operation_in_progress) : std::error_code{};
}

template <typename Work>
GuardResult run_on_mapped_dispatcher(MappedFileBytes full_view, Work &work) noexcept {
    const auto invoke = [](void *context) noexcept {
#ifdef MAPPED_FILE_IO_TEST_MAPPED_HOOK
        testing::before_access();
#endif
        (*static_cast<Work *>(context))();
    };
#ifdef __linux__
    const auto *dispatcher = shared_dispatcher.load();
    if (!dispatcher)
        return {std::make_error_code(std::errc::operation_not_supported)};
    const auto result = dispatcher->run(full_view.data(), full_view.size(), invoke, &work);
    if (result < 0)
        return {std::error_code(-result, std::generic_category())};
    return {{}, result == 1};
#else
    return run_owner_checkpoint(full_view, invoke, &work);
#endif
}

} // namespace

//endregion Mapped signal dispatcher

//region File pool

namespace {

[[nodiscard]] bool valid_path_form(std::string_view path) noexcept {
    return !path.empty() && path.find('\0') == std::string_view::npos;
}

struct FileIdentity {
    // Preserve the native stat identity field widths.
    decltype(std::declval<struct stat>().st_dev) device;
    decltype(std::declval<struct stat>().st_ino) inode;

    bool operator==(const FileIdentity &) const = default;
};

[[nodiscard]] std::expected<FileIdentity, std::error_code>
path_identity(const std::filesystem::path &path, struct stat *observed = nullptr) noexcept {
    struct stat info{};
    int status;
    do {
        status = ::stat(path.c_str(), &info);
    } while (status == -1 && errno == EINTR);
    if (status == -1)
        return std::unexpected(std::error_code(errno, std::generic_category()));
    if (!S_ISREG(info.st_mode))
        return std::unexpected(FileError::not_regular_file);
    if (observed)
        *observed = info;
    return FileIdentity{info.st_dev, info.st_ino};
}

[[nodiscard]] std::error_code file_status(int fd, struct stat &info) noexcept {
    int result;
    do {
        result = ::fstat(fd, &info);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? std::error_code(errno, std::generic_category()) : std::error_code{};
}

struct MappedStamp {
    std::size_t size;
    decltype(timespec::tv_sec) seconds;
    decltype(timespec::tv_nsec) nanoseconds;

    bool operator==(const MappedStamp &) const = default;
};

struct ReadMapping {
    const std::byte *data = nullptr;
    const MappedStamp stamp;

    explicit ReadMapping(MappedStamp observed) noexcept : stamp(observed) {}
    ReadMapping(const ReadMapping &) = delete;
    ReadMapping &operator=(const ReadMapping &) = delete;
    ~ReadMapping() {
        if (data)
            ::munmap(const_cast<std::byte *>(data), stamp.size);
    }
};

struct CachedFileMapping {
    std::mutex mutex;
    std::shared_ptr<const ReadMapping> view;
};

enum class FileAccess { read, write, read_write };

struct OwnedDescriptor {
    int fd;
    explicit OwnedDescriptor(int descriptor = -1) noexcept : fd(descriptor) {}
    OwnedDescriptor(const OwnedDescriptor &) = delete;
    OwnedDescriptor &operator=(const OwnedDescriptor &) = delete;
    ~OwnedDescriptor() { std::ignore = close(); }

    [[nodiscard]] std::error_code close() noexcept {
        const int descriptor = std::exchange(fd, -1);
        if (descriptor != -1 && ::close(descriptor) == -1)
            return {errno, std::generic_category()};
        return {};
    }
};

struct PooledFile {
    const FileIdentity identity;
    CachedFileMapping mapping;
    std::mutex writer_mutex;
    // Lazily allocated and used only under this file's writer mutex/lease.
    std::unique_ptr<std::byte[]> backup_scratch;
    std::mutex reader_mutex;
    std::size_t active_readers = 0;
    std::atomic_bool retired{false};

    explicit PooledFile(FileIdentity id) : identity(id) {}

    // Called under the pool mutex. Separate opens keep read and write OFD locks independent.
    std::expected<std::shared_ptr<OwnedDescriptor>, std::error_code> descriptor(const std::filesystem::path &path, FileAccess access) {
        auto &slot = descriptors_[static_cast<std::size_t>(access)];
        if (slot)
            return slot;
        auto owned = std::make_shared<OwnedDescriptor>();
        constexpr std::array modes{O_RDONLY, O_WRONLY, O_RDWR};
        do {
            owned->fd = ::open(path.c_str(), modes[static_cast<std::size_t>(access)] | O_NONBLOCK | O_CLOEXEC);
        } while (owned->fd == -1 && errno == EINTR);
        if (owned->fd == -1)
            return std::unexpected(std::error_code(errno, std::generic_category()));

        struct stat info{};
        if (const auto error = file_status(owned->fd, info))
            return std::unexpected(error);
        if (!S_ISREG(info.st_mode) || identity != FileIdentity{info.st_dev, info.st_ino})
            return std::unexpected(make_error_code(FileError::file_changed));
        slot = std::move(owned);
        return slot;
    }

private:
    friend class FilePool;
    std::array<std::shared_ptr<OwnedDescriptor>, 3> descriptors_;
};

std::expected<std::filesystem::path, std::error_code> descriptor_path(int fd) {
    std::filesystem::path path;
#if defined(__linux__)
    std::error_code error;
    path = std::filesystem::read_symlink(std::filesystem::path("/proc/self/fd") / std::to_string(fd), error);
    if (error) return std::unexpected(error);
#elif defined(F_GETPATH)
    std::array<char, PATH_MAX> buffer{};
    int result;
    do { result = ::fcntl(fd, F_GETPATH, buffer.data()); } while (result == -1 && errno == EINTR);
    if (result == -1) return std::unexpected(std::error_code(errno, std::generic_category()));
    path = buffer.data();
#else
    (void)fd;
#endif
    if (!path.is_absolute())
        return std::unexpected(std::make_error_code(std::errc::operation_not_supported));
    return path;
}

// Move-only admission held by a borrowed lease until after its OFD unlock.
// Only integers and function pointers cross the shared dispatcher's C ABI.
class BorrowedFileAdmission {
    std::uint64_t device_ = 0, inode_ = 0;
    void (*release_)(std::uint64_t, std::uint64_t) noexcept = nullptr;
public:
    BorrowedFileAdmission() noexcept = default;
    BorrowedFileAdmission(const BorrowedFileAdmission &) = delete;
    BorrowedFileAdmission &operator=(const BorrowedFileAdmission &) = delete;
    BorrowedFileAdmission(BorrowedFileAdmission &&other) noexcept
        : device_(other.device_), inode_(other.inode_), release_(std::exchange(other.release_, nullptr)) {}
    ~BorrowedFileAdmission() { if (release_) release_(device_, inode_); }

    std::error_code acquire(FileIdentity identity, bool wait) {
        static_assert(sizeof(identity.device) <= sizeof(device_) && sizeof(identity.inode) <= sizeof(inode_));
        auto acquire = acquire_owner_borrowed;
        auto release = release_owner_borrowed;
#ifdef __linux__
        if (auto error = ensure_mapped_handler_installed()) return error;
        const auto *dispatcher = shared_dispatcher.load();
        if (dispatcher->active_on_thread())
            return std::make_error_code(std::errc::operation_in_progress);
        acquire = dispatcher->acquire_borrowed;
        release = dispatcher->release_borrowed;
#endif
        const auto device = static_cast<std::uint64_t>(identity.device);
        const auto inode = static_cast<std::uint64_t>(identity.inode);
        if (const int error = acquire(device, inode, wait))
            return {error, std::generic_category()};
        device_ = device;
        inode_ = inode;
        release_ = release;
        return {};
    }
};

class FilePool {
    using Entry = std::shared_ptr<PooledFile>;
    std::list<Entry> files_;
    std::mutex mutex_;

    // Identity keys share mappings and synchronization across path/fd aliases.
    std::expected<Entry, std::error_code> lookup(FileIdentity identity) {
        auto found = std::ranges::find_if(files_, [&](const Entry &entry) { return entry->identity == identity; });
        if (found != files_.end()) {
            if (!(*found)->retired) {
                files_.splice(files_.end(), files_, found);
                return *found;
            }
            if (found->use_count() > 1)
                return std::unexpected(make_error_code(FileError::file_changed));
            files_.erase(found);
        }
        if (files_.size() >= tuning::pool_capacity) {
            auto idle = std::ranges::find_if(files_, [](const Entry &entry) { return entry.use_count() == 1; });
            if (idle == files_.end())
                return std::unexpected(std::make_error_code(std::errc::no_buffer_space));
            files_.erase(idle);
        }
        auto owner = std::make_shared<PooledFile>(identity);
        files_.push_back(owner);
        return owner;
    }

public:
    using Access = FileAccess;
    struct Lease {
        Entry owner;
        std::shared_ptr<OwnedDescriptor> descriptor;
        Access access;
        std::filesystem::path path;
        int borrowed_fd = -1;
        BorrowedFileAdmission borrowed_admission;
        [[nodiscard]] bool borrowed() const noexcept { return borrowed_fd >= 0; }
        [[nodiscard]] int fd() const noexcept { return borrowed() ? borrowed_fd : descriptor->fd; }
        [[nodiscard]] FileIdentity identity() const noexcept { return owner->identity; }
        [[nodiscard]] CachedFileMapping &cached_state() const noexcept { return owner->mapping; }
        void retire() const noexcept { FilePool::shared().retire(*this); }
    };
private:
    void retire(const Lease &lease) {
        const std::lock_guard guard(mutex_);
        lease.owner->retired = true;
        if (!lease.borrowed())
            lease.owner->descriptors_[static_cast<std::size_t>(lease.access)].reset();
    }

public:
    static FilePool &shared() {
        static FilePool pool;
        return pool;
    }
    std::expected<Lease, std::error_code> acquire(const std::filesystem::path &path, Access access = Access::read) {
        const auto identity = path_identity(path);
        if (!identity) return std::unexpected(identity.error());
        const std::lock_guard guard(mutex_);
        auto entry = lookup(*identity);
        if (!entry) return std::unexpected(entry.error());
        const auto fd = (*entry)->descriptor(path, access);
        if (!fd) return std::unexpected(fd.error());
        return Lease{std::move(*entry), *fd, access, path, -1, {}};
    }
    std::expected<Lease, std::error_code> acquire(int fd, Access access, bool wait = true) {
        struct stat info{};
        if (auto error = file_status(fd, info)) return std::unexpected(error);
        if (!S_ISREG(info.st_mode)) return std::unexpected(make_error_code(FileError::not_regular_file));
        int flags;
        do { flags = ::fcntl(fd, F_GETFL); } while (flags == -1 && errno == EINTR);
        if (flags == -1) return std::unexpected(std::error_code(errno, std::generic_category()));
#ifdef O_PATH
        if (flags & O_PATH) return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
#endif
        const auto mode = flags & O_ACCMODE;
        if ((access == Access::read && mode == O_WRONLY) ||
            (access == Access::write && mode == O_RDONLY) ||
            (access == Access::read_write && mode != O_RDWR))
            return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
        if (access != Access::read && (flags & O_APPEND))
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        Entry entry;
        {
            const std::lock_guard guard(mutex_);
            auto found = lookup({info.st_dev, info.st_ino});
            if (!found) return std::unexpected(found.error());
            entry = std::move(*found);
        }
        // Never wait on an operation while holding the pool mutex.
        BorrowedFileAdmission admission;
        if (auto error = admission.acquire(entry->identity, wait))
            return std::unexpected(error);
        if (entry->retired) return std::unexpected(make_error_code(FileError::file_changed));
        return Lease{std::move(entry), {}, access, {}, fd, std::move(admission)};
    }
};

std::expected<FilePool::Lease, std::error_code> acquire_file(std::string_view raw_path, FileAccess access) {
    if (!valid_path_form(raw_path))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    return FilePool::shared().acquire(std::filesystem::absolute(std::filesystem::path(raw_path)), access);
}
std::expected<FilePool::Lease, std::error_code> acquire_file(int fd, FileAccess access) {
    return FilePool::shared().acquire(fd, access);
}

// Cooperative whole-file locks
std::error_code set_file_lock(int fd, short kind, bool wait = true) noexcept {
#if defined(F_OFD_SETLKW) && defined(F_OFD_SETLK)
    struct flock range{};
    range.l_type = kind;
    range.l_whence = SEEK_SET;
    int result;
    do {
        result = ::fcntl(fd, kind == F_UNLCK || !wait ? F_OFD_SETLK : F_OFD_SETLKW, &range);
    } while (result == -1 && errno == EINTR);
    // A kernel predating OFD locks rejects this valid whole-file command with EINVAL.
    if (result == -1 && errno == EINVAL)
        return std::make_error_code(std::errc::operation_not_supported);
    if (result == -1)
        return {errno, std::generic_category()};
    return {};
#else
    (void)fd;
    (void)kind;
    (void)wait;
    return std::make_error_code(std::errc::operation_not_supported);
#endif
}

// Path readers share a pooled OFD lock until the last reader exits. Borrowed
// submissions hold their process-wide admission until after their own unlock.
class SharedReadLock {
    const FilePool::Lease &lease_;
    bool held_ = false;
public:
    explicit SharedReadLock(const FilePool::Lease &lease) : lease_(lease) {}
    SharedReadLock(const SharedReadLock &) = delete;
    ~SharedReadLock() { std::ignore = unlock(); }
    std::error_code lock() {
        if (lease_.borrowed()) {
            auto error = set_file_lock(lease_.fd(), F_RDLCK);
            held_ = !error;
            return error;
        }
        auto &file = *lease_.owner;
        const std::lock_guard guard(file.reader_mutex);
        if (file.active_readers == 0) {
            if (auto error = set_file_lock(lease_.fd(), F_RDLCK))
                return error;
        }
        ++file.active_readers;
        held_ = true;
        return {};
    }
    std::error_code unlock() noexcept {
        if (!held_)
            return {};
        if (lease_.borrowed()) {
            held_ = false;
            auto error = set_file_lock(lease_.fd(), F_UNLCK);
            if (error) lease_.retire();
            return error;
        }
        const std::lock_guard guard(lease_.owner->reader_mutex);
        held_ = false;
        if (--lease_.owner->active_readers == 0) {
            if (auto error = set_file_lock(lease_.fd(), F_UNLCK)) {
                lease_.retire();
                return error;
            }
        }
        return {};
    }
};

class WriteFileLock {
public:
    explicit WriteFileLock(FilePool::Lease &lease) noexcept : lease_(lease) {}
    WriteFileLock(const WriteFileLock &) = delete;
    WriteFileLock &operator=(const WriteFileLock &) = delete;

    ~WriteFileLock() { std::ignore = unlock(); }

    [[nodiscard]] std::error_code lock(bool wait = true) noexcept {
        auto error = set_file_lock(lease_.fd(), F_WRLCK, wait);
        locked_ = !error;
        return error;
    }

    [[nodiscard]] std::error_code unlock() noexcept {
        if (!std::exchange(locked_, false))
            return {};
        auto error = set_file_lock(lease_.fd(), F_UNLCK);
        if (error)
            lease_.retire();
        return error;
    }

private:
    FilePool::Lease &lease_;
    bool locked_ = false;
};

} // namespace

//endregion File pool

//region Shared file I/O

namespace {

[[nodiscard]] std::error_code flush_file(int fd) noexcept {
    int result;
    do {
        result = ::fsync(fd);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? std::error_code(errno, std::generic_category()) : std::error_code{};
}

struct ExactTransfer {
    std::error_code error;
    std::size_t done = 0;
    std::size_t attempted = 0;
};

[[nodiscard]] std::error_code pread_exact(int fd, std::byte *destination,
                                          std::int64_t offset, std::size_t size,
                                          ExactTransfer *failure = nullptr) noexcept {
    constexpr auto max_count = static_cast<std::size_t>(std::numeric_limits<ssize_t>::max());
    std::size_t done = 0;
    while (done < size) {
        const std::size_t count = std::min(size - done, max_count);
        const auto start = static_cast<off_t>(offset + static_cast<std::int64_t>(done));
        const ssize_t result = ::pread(fd, destination + done, count, start);
        if (result == -1 && errno == EINTR)
            continue;
        if (result <= 0) {
            const auto error = result == 0 ? make_error_code(FileError::unexpected_eof)
                                           : std::error_code(errno, std::generic_category());
            if (failure)
                *failure = {error, done, count};
            return error;
        }
        done += static_cast<std::size_t>(result);
    }
    return {};
}

[[nodiscard]] ExactTransfer pwrite_exact(int fd, std::span<const std::byte> source,
                                         std::int64_t offset) noexcept {
    constexpr std::size_t native_pwrite_limit = 0x7ffff000;
    constexpr auto max_count = std::min(native_pwrite_limit,
                                        static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
    std::size_t done = 0;
    while (done < source.size()) {
        const auto count = std::min(source.size() - done, max_count);
        const auto start = static_cast<off_t>(offset + static_cast<std::int64_t>(done));
        const auto result = ::pwrite(fd, source.data() + done, count, start);
        if (result == -1) {
            if (errno == EINTR)
                continue;
            return {{errno, std::generic_category()}, done, count};
        }
        if (result == 0)
            return {std::make_error_code(std::errc::io_error), done, count};
        done += static_cast<std::size_t>(result);
    }
    return {{}, done, 0};
}


} // namespace

//endregion Shared file I/O

//region Worker execution

namespace {

struct WorkerRange {
    std::size_t begin;
    std::size_t size;
};

// Distribute the remainder one item at a time to the first workers.
constexpr WorkerRange worker_range(std::size_t total, std::size_t workers, std::size_t index) noexcept {
    const auto base = total / workers;
    const auto extra = total % workers;
    return {base * index + std::min(index, extra), base + (index < extra ? 1U : 0U)};
}
thread_local bool in_worker_team = false;


// Each library image owns its helpers. A submission borrows only idle slots;
// a simultaneous caller can always run on its own thread without waiting for one.
class WorkerPool {
    enum class State : unsigned { idle, reserved, running, finished, stopping };
    struct Batch {
        void *context;
        void (*execute)(void *, std::size_t, std::size_t) noexcept;
        std::size_t count = 1;
        sigset_t mask{};
    };
    struct Slot {
        std::atomic<State> state{State::idle};
        std::thread thread;
        Batch *batch{};
        std::size_t index{};
    };
    std::array<Slot, tuning::max_workers - 1> slots_{};

    static void serve(Slot &slot) noexcept {
        sigset_t parked_mask{};
        sigfillset(&parked_mask);
        ::pthread_sigmask(SIG_SETMASK, &parked_mask, nullptr);
        in_worker_team = true;
        for (;;) {
            const auto state = slot.state.load(std::memory_order_acquire);
            if (state == State::stopping)
                return;
            if (state != State::running) {
                slot.state.wait(state, std::memory_order_acquire);
                continue;
            }
            auto &batch = *slot.batch;
            // A reused thread must see this submitter's mask, including SIGBUS.
            ::pthread_sigmask(SIG_SETMASK, &batch.mask, nullptr);
            batch.execute(batch.context, slot.index, batch.count);
            ::pthread_sigmask(SIG_SETMASK, &parked_mask, nullptr);
            slot.state.store(State::finished, std::memory_order_release);
            slot.state.notify_all();
        }
    }

public:
    // Destruction follows the last API call, as required for unloading an image.
    ~WorkerPool() {
        for (auto &slot : slots_) {
            if (slot.thread.joinable()) {
                slot.state.store(State::stopping, std::memory_order_release);
                slot.state.notify_all();
                slot.thread.join();
            }
        }
    }

    template<class Work>
    void run(std::size_t requested, Work &work) noexcept {
        Batch batch{&work, [](void *ctx, std::size_t index, std::size_t count) noexcept {
            (*static_cast<Work *>(ctx))(index, count);
        }};
        if (::pthread_sigmask(SIG_SETMASK, nullptr, &batch.mask) != 0) {
            work(0, 1);
            return;
        }
        std::array<Slot *, tuning::max_workers - 1> borrowed{};
        bool can_grow = true;
        for (auto &slot : slots_) {
            if (batch.count >= requested)
                break;
            auto expected = State::idle;
            if (!slot.state.compare_exchange_strong(expected, State::reserved, std::memory_order_acquire))
                continue;
            if (!slot.thread.joinable() && can_grow) {
                try {
#ifdef MAPPED_FILE_IO_TEST_WORKER_LAUNCH
                    testing::before_worker_launch(batch.count);
#endif
                    slot.thread = std::thread(serve, std::ref(slot));
                } catch (const std::system_error &) {
                    can_grow = false;
                } catch (const std::bad_alloc &) {
                    can_grow = false;
                }
            }
            if (!slot.thread.joinable()) {
                slot.state.store(State::idle, std::memory_order_release);
                continue;
            }
            borrowed[batch.count - 1] = &slot;
            slot.index = batch.count++;
            slot.batch = &batch;
        }

        const auto helpers = std::span(borrowed).first(batch.count - 1);
        for (auto *slot : helpers) {
            slot->state.store(State::running, std::memory_order_release);
            slot->state.notify_all();
        }
        in_worker_team = true;
        work(0, batch.count);
        in_worker_team = false;
        for (auto *slot : helpers) {
            slot->state.wait(State::running, std::memory_order_acquire);
            slot->state.store(State::idle, std::memory_order_release);
        }
    }
};

WorkerPool &worker_pool() noexcept {
    static WorkerPool pool;
    return pool;
}

template<class Work>
void run_workers(std::size_t requested, Work work) noexcept {
    static_assert(std::is_nothrow_invocable_v<Work &, std::size_t, std::size_t>);
    if (tuning::max_workers == 1 || requested <= 1 || in_worker_team) {
        work(0, 1);
        return;
    }
    worker_pool().run(requested, work);
}

// Static ranges preserve submission order within each worker.
template<class Work>
void for_each_job(std::size_t jobs, std::size_t workers, Work work) noexcept {
    run_workers(workers, [&](std::size_t index, std::size_t count) noexcept {
        const auto range = worker_range(jobs, count, index);
        for (auto i = range.begin; i < range.begin + range.size; ++i)
            work(i, index);
    });
}

} // namespace

//endregion Worker execution

//region Mapped reads

namespace {

using MappedClock = std::chrono::steady_clock;

const timespec &mapped_mtime(const struct stat &info) noexcept {
#ifdef __APPLE__
    return info.st_mtimespec;
#else
    return info.st_mtim;
#endif
}

std::expected<MappedStamp, std::error_code> mapped_stamp(int fd) noexcept {
    struct stat info{};
    if (const auto error = file_status(fd, info))
        return std::unexpected(error);
    constexpr auto limit = static_cast<std::uintmax_t>(std::numeric_limits<std::ptrdiff_t>::max());
    if (info.st_size < 0 || static_cast<std::uintmax_t>(info.st_size) > limit)
        return std::unexpected(std::make_error_code(std::errc::value_too_large));
    return MappedStamp{static_cast<std::size_t>(info.st_size), mapped_mtime(info).tv_sec, mapped_mtime(info).tv_nsec};
}

struct PreparedView {
    std::shared_ptr<const ReadMapping> view;
    std::size_t size = 0;
    bool needs_settle = false;
};

std::expected<PreparedView, std::error_code>
prepare_mapped_view(const FilePool::Lease &file,
                    const std::shared_ptr<const ReadMapping> &failed_view,
                    std::optional<std::size_t> settled_size, const struct stat *admission) {
    auto &cache = file.cached_state();
    const std::lock_guard lock(cache.mutex);
    // Pool admission already sampled this inode. Reuse that stamp on a warm hit.
    if (admission && cache.view && cache.view != failed_view) {
        const auto &stamp = cache.view->stamp;
        if (admission->st_size >= 0 && static_cast<std::uintmax_t>(admission->st_size) == stamp.size &&
            mapped_mtime(*admission).tv_sec == stamp.seconds &&
            mapped_mtime(*admission).tv_nsec == stamp.nanoseconds)
            return PreparedView{cache.view, stamp.size};
    }
    const auto stamp = mapped_stamp(file.fd());
    if (!stamp)
        return std::unexpected(stamp.error());

    if (cache.view && cache.view->stamp.size > stamp->size && settled_size != stamp->size)
        return PreparedView{{}, stamp->size, true};
    if (cache.view && cache.view != failed_view && cache.view->stamp == *stamp)
        return PreparedView{cache.view, stamp->size};

    auto view = std::make_shared<ReadMapping>(*stamp);
    if (stamp->size != 0) {
        void *address = ::mmap(nullptr, stamp->size, PROT_READ, MAP_SHARED, file.fd(), 0);
        if (address == MAP_FAILED)
            return std::unexpected(std::error_code(errno, std::generic_category()));
        view->data = static_cast<const std::byte *>(address);
        const auto after = mapped_stamp(file.fd());
        if (!after)
            return std::unexpected(after.error());
        if (after->size < stamp->size)
            return PreparedView{{}, after->size, true};
    }
    cache.view = std::move(view);
    return PreparedView{cache.view, stamp->size};
}

std::error_code mapped_identity(const std::filesystem::path &path, FileIdentity expected,
                                struct stat *observed = nullptr) noexcept {
    const auto identity = path_identity(path, observed);
    if (!identity)
        return identity.error() == FileError::not_regular_file
                   ? make_error_code(FileError::file_changed) : identity.error();
    return *identity == expected ? std::error_code{} : make_error_code(FileError::file_changed);
}

// Descriptor reads follow the supplied inode even when it has no usable pathname.
std::error_code mapped_identity(const FilePool::Lease &file, struct stat *observed = nullptr) noexcept {
    if (!file.path.empty()) return mapped_identity(file.path, file.identity(), observed);
    struct stat info{};
    if (auto error = file_status(file.fd(), info)) return error;
    if (!S_ISREG(info.st_mode) || FileIdentity{info.st_dev, info.st_ino} != file.identity())
        return FileError::file_changed;
    if (observed) *observed = info;
    return {};
}

std::expected<std::size_t, std::error_code>
settle_mapped_size(const FilePool::Lease &file,
                   MappedClock::time_point deadline) {
    std::optional<std::size_t> previous;
    auto stable_since = MappedClock::now();
    for (;;) {
        const auto now = MappedClock::now();
        if (now >= deadline)
            return std::unexpected(FileError::mapping_recovery_timed_out);
        if (const auto error = mapped_identity(file))
            return std::unexpected(error);
        const auto stamp = mapped_stamp(file.fd());
        if (!stamp)
            return std::unexpected(stamp.error());
        if (previous != stamp->size) {
            previous = stamp->size;
            stable_since = now;
        } else if (now - stable_since >= MappedReadTuning::stability_window) {
            return stamp->size;
        }
        std::this_thread::sleep_until(std::min(deadline, now + MappedReadTuning::poll_interval));
    }
}

// Mapped read attempts and truncation recovery
struct ReadAttempt {
    GuardResult guard{};
    std::error_code error;
};

using ReadJobs = std::span<const std::unique_ptr<ReadJob>>;

ReadAttempt run_read_attempt(MappedFileBytes bytes, ReadJobs jobs, ReadHint hint) {
    constexpr auto max_workers = tuning::max_read_workers;
    ReadAttempt attempt;
    const auto cutoff = hint == ReadHint::compute_heavy ? tuning::min_parallel_compute_jobs : tuning::min_parallel_read_jobs;
    auto workers = jobs.size() >= cutoff ? std::min(max_workers, jobs.size()) : 1;
    std::array<ReadAttempt, max_workers> outcomes{};
    run_workers(workers, [&](std::size_t part, std::size_t count) noexcept {
        auto &outcome = outcomes[part];
        const auto range = worker_range(jobs.size(), count, part);
        auto work = [&]() noexcept {
            for (const auto &job : jobs.subspan(range.begin, range.size)) {
                outcome.error = job->invoke(bytes);
                if (outcome.error)
                    break;
            }
        };
        outcome.guard = run_on_mapped_dispatcher(bytes, work);
    });
    for (const auto &outcome : outcomes) {
        if (!attempt.guard.error)
            attempt.guard.error = outcome.guard.error;
        attempt.guard.fault |= outcome.guard.fault;
        if (!attempt.error)
            attempt.error = outcome.error;
    }
    return attempt;
}

template<class File, class Attempt>
std::error_code with_read_mapping(File target,
                                 Attempt &&attempt) {
    struct stat admission{};
    auto file = acquire_file(target, FileAccess::read);
    if (!file)
        return file.error();
    if (auto error = check_cross_image_admission()) return error;
    SharedReadLock lock(*file);
    if (auto error = lock.lock())
        return error;
    if (auto error = mapped_identity(*file, &admission))
        return error;
    std::shared_ptr<const ReadMapping> failed_view;
    std::optional<MappedClock::time_point> deadline;
    std::optional<std::size_t> settled_size;
    const auto settle_for_retry = [&]() -> std::error_code {
        if (!deadline)
            deadline = MappedClock::now() + MappedReadTuning::recovery_budget;
        const auto stable = settle_mapped_size(*file, *deadline);
        if (!stable)
            return stable.error();
        settled_size = *stable;
        return {};
    };
    for (;;) {
        if (deadline && MappedClock::now() >= *deadline)
            return FileError::mapping_recovery_timed_out;
        auto prepared = prepare_mapped_view(*file, failed_view, settled_size, deadline ? nullptr : &admission);
        if (!prepared)
            return prepared.error();
        // A shrink during view preparation requires settling before reading.
        if (prepared->needs_settle) {
            if (const auto error = settle_for_retry())
                return error;
            continue;
        }

        const MappedFileBytes full_view(prepared->view->data, prepared->size);
        if (auto error = ensure_mapped_handler_installed())
            return error;
        const auto result = attempt(full_view);
        if (result.guard.error)
            return result.guard.error;

#ifdef MAPPED_FILE_IO_TEST_MAPPED_HOOK
        if (result.guard.fault)
            testing::after_fault();
#endif
        if (!result.guard.fault) {
            struct stat after{};
            if (const auto error = mapped_identity(*file, &after))
                return error;
            if (after.st_size >= 0 && static_cast<std::uintmax_t>(after.st_size) >= prepared->size) {
                if (auto error = lock.unlock())
                    return error;
                return result.error;
            }
        }

        // Replay after an in-range fault or a post-read shrink into the range.
        // A same-size regrowth must still replace the view from this attempt.
        failed_view = std::move(prepared->view);
        if (const auto error = settle_for_retry())
            return error;
    }
}

} // namespace

//endregion Mapped reads

//region Mapped writes

namespace {

[[nodiscard]] std::error_code check_path_identity(const std::filesystem::path &path,
                                                 FileIdentity expected, struct stat *observed = nullptr) noexcept {
    const auto identity = path_identity(path, observed);
    if (!identity) {
        if (identity.error() == std::errc::no_such_file_or_directory ||
            identity.error() == FileError::not_regular_file)
            return FileError::file_changed;
        return identity.error();
    }
    return *identity == expected ? std::error_code{} : make_error_code(FileError::file_changed);
}

// Fd calls follow the open object; path calls also verify the supplied name.
std::error_code check_file_identity(const FilePool::Lease &file, struct stat *status = nullptr) {
    struct stat info{};
    if (auto error = file_status(file.fd(), info)) return error;
    if (!S_ISREG(info.st_mode) || FileIdentity{info.st_dev, info.st_ino} != file.identity())
        return FileError::file_changed;
    if (!file.borrowed()) {
        if (auto error = check_path_identity(file.path, file.identity())) return error;
    }
    if (status) *status = info;
    return {};
}

[[nodiscard]] std::error_code check_baseline(int fd, const struct stat &before) noexcept {
    struct stat current{};
    if (const auto error = file_status(fd, current))
        return error;
#if defined(__APPLE__)
    const auto &mtime = current.st_mtimespec;
    const auto &ctime = current.st_ctimespec;
    const auto &old_mtime = before.st_mtimespec;
    const auto &old_ctime = before.st_ctimespec;
#else
    const auto &mtime = current.st_mtim;
    const auto &ctime = current.st_ctim;
    const auto &old_mtime = before.st_mtim;
    const auto &old_ctime = before.st_ctim;
#endif
    if (before.st_size != current.st_size || mtime.tv_sec != old_mtime.tv_sec || mtime.tv_nsec != old_mtime.tv_nsec ||
        ctime.tv_sec != old_ctime.tv_sec || ctime.tv_nsec != old_ctime.tv_nsec)
        return FileError::file_changed;
    return {};
}

[[nodiscard]] std::filesystem::path recovery_name(const std::filesystem::path &canonical) {
    auto name = canonical.stem();
    name += ".backup";
    name += canonical.extension();
    return name;
}

[[nodiscard]] std::error_code check_recovery_file(const std::filesystem::path &canonical) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(canonical.parent_path() / recovery_name(canonical), error);
    if (std::filesystem::exists(status))
        return FileError::recovery_required;
    return error == std::errc::no_such_file_or_directory ? std::error_code{} : error;
}

// Write planning
struct WriteOperation {
    std::int64_t offset;
    std::span<const std::byte> source;
    std::size_t request_index;

    [[nodiscard]] std::int64_t end() const noexcept {
        return offset + static_cast<std::int64_t>(source.size());
    }

    // Callers clip the file range to this operation before taking a slice.
    [[nodiscard]] std::span<const std::byte> source_slice(std::int64_t begin, std::int64_t stop) const noexcept {
        return source.subspan(static_cast<std::size_t>(begin - offset),
                              static_cast<std::size_t>(stop - begin));
    }
};

struct MoveOperation {
    std::int64_t source;
    std::int64_t destination;
    std::int64_t size;
};

struct MappedRegion {
    explicit MappedRegion(std::size_t size) noexcept : length(size) {}
    MappedRegion(const MappedRegion &) = delete;
    MappedRegion &operator=(const MappedRegion &) = delete;

    ~MappedRegion() {
        // Retry any mapping still owned when the write plan leaves scope.
        std::ignore = unmap();
    }

    [[nodiscard]] std::error_code unmap() noexcept {
        if (address == MAP_FAILED)
            return {};
        int result;
        do {
            result = ::munmap(address, length);
        } while (result == -1 && errno == EINTR);
        if (result == -1)
            return {errno, std::generic_category()};
        address = MAP_FAILED;
        return {};
    }

    const std::size_t length;
    void *address = MAP_FAILED;
};

struct WritePlan {
    std::array<WriteOperation, 1> single{};
    std::vector<WriteOperation> writes;
    std::vector<MoveOperation> moves;
    std::vector<WriteRange> zeroes;
    std::int64_t size = 0;
    bool inline_write = false;
    bool mixed = false;

    [[nodiscard]] std::span<const WriteOperation> operations() const noexcept {
        if (inline_write)
            return single;
        return writes;
    }
};

[[nodiscard]] bool valid_backup_path_form(std::string_view path) noexcept {
    if (!valid_path_form(path))
        return false;
    const auto separator = path.rfind('/');
    const auto name = separator == std::string_view::npos ? path : path.substr(separator + 1);
    return !name.empty() && name != "." && name != "..";
}

[[nodiscard]] std::size_t edit_size(const WriteRequest &request) noexcept {
    return request.kind == EditKind::erase ? request.erase_count : request.source.size();
}

// Original-coordinate edit validation and layout for staged mapped publication.
[[nodiscard]] std::errc write_shape_error(const WriteRequest &request) noexcept {
    if (request.file_offset < 0)
        return std::errc::invalid_argument;
    switch (request.kind) {
    case EditKind::erase:
        if (!request.source.empty())
            return std::errc::invalid_argument;
        break;
    case EditKind::overwrite:
    case EditKind::insert:
        if (request.erase_count != 0)
            return std::errc::invalid_argument;
        break;
    default:
        return std::errc::invalid_argument;
    }
    const auto size = edit_size(request);
    const auto room = std::numeric_limits<std::int64_t>::max() - request.file_offset;
    if (!std::in_range<std::int64_t>(size) ||
        (request.kind != EditKind::insert && size > static_cast<std::uint64_t>(room)))
        return std::errc::value_too_large;
    return {};
}

[[nodiscard]] std::error_code validate_write_requests(std::span<const WriteRequest> requests,
                                                     std::size_t &effective,
                                                     WriteFailure &failure) {
    std::vector<std::errc> errors;
    if (requests.size() >= WriteTuning::minimum_parallel_plan_requests &&
        requests.size() <= WriteTuning::maximum_requests && !in_worker_team) {
        errors.resize(requests.size());
        for_each_job(requests.size(), WriteTuning::max_write_workers, [&](std::size_t i, std::size_t) noexcept {
            errors[i] = write_shape_error(requests[i]);
        });
    }
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto &request = requests[i];
        auto error = errors.empty() ? write_shape_error(request) : errors[i];
        if (error == std::errc{} && edit_size(request) != 0 && ++effective > WriteTuning::maximum_requests)
            error = std::errc::value_too_large;
        if (error != std::errc{}) {
            failure.request_index = i;
            failure.original_request_offset = request.file_offset;
            return std::make_error_code(error);
        }
    }
    return {};
}

void resolve_overlaps(std::vector<WriteOperation> &writes) {
    const auto out_of_order = [](const auto &left, const auto &right) { return left.end() > right.offset; };
    if (std::ranges::adjacent_find(writes, out_of_order) == writes.end())
        return;
    std::ranges::sort(writes, {}, &WriteOperation::offset);
    if (std::ranges::adjacent_find(writes, out_of_order) == writes.end())
        return;

    const auto submitted_earlier = [](const WriteOperation *left, const WriteOperation *right) {
        return left->request_index < right->request_index;
    };
    std::priority_queue<const WriteOperation *, std::vector<const WriteOperation *>, decltype(submitted_earlier)>
        active(submitted_earlier);
    std::vector<WriteOperation> resolved;
    resolved.reserve(writes.size());
    auto next = writes.begin();
    auto cursor = next->offset;
    while (next != writes.end() || !active.empty()) {
        while (!active.empty() && active.top()->end() <= cursor)
            active.pop();
        if (active.empty()) {
            if (next == writes.end())
                break;
            cursor = next->offset;
        }
        while (next != writes.end() && next->offset == cursor)
            active.push(&*next++);
        const auto &winner = *active.top();
        const auto end = next == writes.end() ? winner.end() : std::min(winner.end(), next->offset);
        if (!resolved.empty() && resolved.back().request_index == winner.request_index &&
            resolved.back().end() == cursor) {
            const auto begin = resolved.back().offset;
            resolved.back().source = winner.source_slice(begin, end);
        } else {
            resolved.push_back({cursor, winner.source_slice(cursor, end),
                                winner.request_index});
        }
        cursor = end;
    }
    writes = std::move(resolved);
}

void plan_writes(std::span<const WriteRequest> requests, std::size_t effective,
                 std::int64_t original_size, WritePlan &plan) {
    plan.size = original_size;
    plan.inline_write = effective == 1;
    if (!plan.inline_write)
        plan.writes.reserve(effective);
    bool ordered_disjoint = true;
    std::int64_t last_end = 0;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto &request = requests[i];
        if (request.source.empty())
            continue;
        const WriteOperation operation{request.file_offset, request.source, i};
        ordered_disjoint &= operation.offset >= last_end;
        last_end = operation.end();
        plan.size = std::max(plan.size, last_end);
        if (plan.inline_write)
            plan.single.front() = operation;
        else
            plan.writes.push_back(operation);
    }
    if (!ordered_disjoint)
        resolve_overlaps(plan.writes);
}

void add_erasure(std::map<std::int64_t, std::int64_t> &erasures, std::int64_t &erased,
                 std::int64_t begin, std::int64_t end) {
    auto next = erasures.lower_bound(begin);
    if (next != erasures.begin() && std::prev(next)->second >= begin)
        --next;
    while (next != erasures.end() && next->first <= end) {
        begin = std::min(begin, next->first);
        end = std::max(end, next->second);
        erased -= next->second - next->first;
        next = erasures.erase(next);
    }
    erasures.emplace_hint(next, begin, end);
    erased += end - begin;
}

[[nodiscard]] std::error_code plan_mixed_layout(std::span<const WriteRequest> requests,
                                                std::int64_t original_size,
                                                WritePlan &plan, WriteFailure &failure) {
    std::vector<WriteOperation> overlays;
    std::vector<std::pair<std::int64_t, std::size_t>> inserts;
    std::map<std::int64_t, std::int64_t> erasures;
    std::int64_t extent = original_size;
    std::int64_t erased = 0;
    std::uint64_t inserted = 0;
    constexpr auto maximum_offset = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto &request = requests[i];
        const auto length = static_cast<std::int64_t>(edit_size(request));
        if (length == 0)
            continue;
        std::error_code error;
        const auto at = request.file_offset;
        switch (request.kind) {
        case EditKind::insert:
            if (at > original_size) {
                error = std::make_error_code(std::errc::invalid_argument);
                break;
            }
            inserts.emplace_back(at, i);
            inserted += static_cast<std::uint64_t>(length);
            if (inserted > static_cast<std::uint64_t>(maximum_offset - (extent - erased))) {
                error = std::make_error_code(std::errc::value_too_large);
                break;
            }
            break;
        case EditKind::erase: {
            if (at + length > original_size) {
                error = std::make_error_code(std::errc::invalid_argument);
                break;
            }
            add_erasure(erasures, erased, at, at + length);
            break;
        }
        case EditKind::overwrite: {
            const auto end = at + length;
            overlays.push_back({at, request.source, i});
            extent = std::max(extent, end);
            break;
        }
        }
        if (!error && inserted > static_cast<std::uint64_t>(maximum_offset - (extent - erased)))
            error = std::make_error_code(std::errc::value_too_large);
        if (error) {
            failure.request_index = i;
            failure.original_request_offset = at;
            return error;
        }
    }

    resolve_overlaps(overlays);
    std::ranges::sort(inserts);
    auto insert = inserts.begin();
    auto erase = erasures.begin();
    auto overlay = overlays.begin();
    std::int64_t cursor = 0;
    std::int64_t output = 0;
    for (;;) {
        while (insert != inserts.end() && insert->first == cursor) {
            const auto index = insert++->second;
            const auto &request = requests[index];
            plan.writes.push_back({output, request.source, index});
            output += static_cast<std::int64_t>(request.source.size());
        }
        if (cursor == extent)
            break;
        while (erase != erasures.end() && erase->second <= cursor)
            ++erase;
        while (overlay != overlays.end() && overlay->end() <= cursor)
            ++overlay;
        auto end = insert == inserts.end() ? extent : insert->first;
        if (erase != erasures.end() && erase->first <= cursor) {
            cursor = std::min(end, erase->second);
            continue;
        }
        if (erase != erasures.end())
            end = std::min(end, erase->first);
        if (overlay != overlays.end() && overlay->offset <= cursor) {
            end = std::min(end, overlay->end());
            plan.writes.push_back({output, overlay->source_slice(cursor, end),
                                   overlay->request_index});
        } else {
            if (overlay != overlays.end())
                end = std::min(end, overlay->offset);
            if (cursor < original_size) {
                end = std::min(end, original_size);
                if (output != cursor)
                    plan.moves.push_back({cursor, output, end - cursor});
            } else if (output < original_size) {
                // Existing bytes in the translated hole must be zeroed explicitly.
                plan.zeroes.push_back({output, std::min(output + (end - cursor), original_size)});
            }
        }
        output += end - cursor;
        cursor = end;
    }
    plan.size = output;
    plan.mixed = true;
    return {};
}

// Caller holds this inode's exclusive lock and has verified its completed resize.
// Shared ownership keeps any previously acquired view alive until its lease ends.
void invalidate_read_mapping(const FilePool::Lease &file) {
    auto &cache = file.cached_state();
    const std::lock_guard lock(cache.mutex);
    cache.view.reset();
}

// Backup snapshots
[[nodiscard]] std::error_code status_at(int fd, const char *name, int flags, struct stat &info) noexcept {
    int result;
    do {
        result = ::fstatat(fd, name, &info, flags);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? std::error_code(errno, std::generic_category()) : std::error_code{};
}

[[nodiscard]] bool same_file(const struct stat &a, const struct stat &b) noexcept {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

[[nodiscard]] std::error_code verify_snapshot_entry(int dir, const char *name,
                                                     const struct stat &expected) noexcept {
    struct stat observed{};
    if (const auto error = status_at(dir, name, AT_SYMLINK_NOFOLLOW, observed)) {
        if (error == std::errc::no_such_file_or_directory)
            return FileError::file_changed;
        return error;
    }
    if (!S_ISREG(observed.st_mode) || !same_file(observed, expected) || observed.st_size != expected.st_size)
        return FileError::file_changed;
    return {};
}

[[nodiscard]] bool publication_unavailable(std::error_code error) noexcept {
    return error == std::errc::invalid_argument || error == std::errc::operation_not_supported ||
           error == std::errc::function_not_supported || error == std::errc::operation_not_permitted ||
           error == std::errc::permission_denied || error == std::errc::no_such_file_or_directory ||
           error == std::errc::is_a_directory;
}

[[nodiscard]] std::error_code check_named_staging_directory(int dir) noexcept {
    struct stat info{};
    if (const auto error = file_status(dir, info))
        return error;
    if (info.st_uid != ::geteuid() || (info.st_mode & (S_IWGRP | S_IWOTH)))
        return std::make_error_code(std::errc::operation_not_supported);
    return {};
}

[[nodiscard]] std::error_code publish_snapshot(int fd, int dir, const char *temporary, const char *name,
                                                 const struct stat &captured, [[maybe_unused]] bool &temporary_remains) noexcept {
#if defined(AT_EMPTY_PATH)
    int linked;
    do {
        linked = ::linkat(fd, "", dir, name, AT_EMPTY_PATH);
    } while (linked == -1 && errno == EINTR);
    if (linked == 0)
        return {};
    std::error_code descriptor_error(errno, std::generic_category());
    if (publication_unavailable(descriptor_error)) {
        std::array<char, 48> proc_name{};
        std::snprintf(proc_name.data(), proc_name.size(), "/proc/self/fd/%d", fd);
        do {
            linked = ::linkat(AT_FDCWD, proc_name.data(), dir, name, AT_SYMLINK_FOLLOW);
        } while (linked == -1 && errno == EINTR);
        if (linked == 0)
            return {};
        descriptor_error = {errno, std::generic_category()};
    }
    if (!publication_unavailable(descriptor_error) || !temporary)
        return descriptor_error;
#else
    (void)fd;
    if (!temporary)
        return std::make_error_code(std::errc::operation_not_supported);
#endif
    if (temporary) {
        const auto check_staging = [&]() noexcept {
            const auto error = check_named_staging_directory(dir);
            return error ? error : verify_snapshot_entry(dir, temporary, captured);
        };
#if defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
#ifdef MAPPED_FILE_IO_TEST_BACKUP_RENAME
        if (!testing::skip_backup_rename()) {
#endif
            long result;
            do {
                if (const auto error = check_staging())
                    return error;
                result = ::syscall(SYS_renameat2, dir, temporary, dir, name, RENAME_NOREPLACE);
            } while (result == -1 && errno == EINTR);
            if (result == 0) {
                temporary_remains = false;
                return {};
            }
            const std::error_code error(errno, std::generic_category());
            if (!publication_unavailable(error))
                return error;
#ifdef MAPPED_FILE_IO_TEST_BACKUP_RENAME
        }
#endif
#endif
        int result_link;
        do {
            if (const auto staging_error = check_staging())
                return staging_error;
            result_link = ::linkat(dir, temporary, dir, name, 0);
        } while (result_link == -1 && errno == EINTR);
        return result_link == -1 ? std::error_code(errno, std::generic_category()) : std::error_code{};
    }
    return std::make_error_code(std::errc::operation_not_supported);
}

[[nodiscard]] std::error_code create_backup_snapshot(int original_fd, const struct stat &baseline,
                                                      const std::filesystem::path &original,
                                                      const std::filesystem::path &canonical,
                                                      std::string_view backup_path, std::span<std::byte> scratch,
                                                      WriteFailure &failure) {
    failure.stage = WriteStage::backup;
    failure.target = WriteTarget::backup;
    std::filesystem::path backup(backup_path);
    if (backup.is_relative())
        backup = original.parent_path() / backup;
    const auto parent = backup.parent_path();
    const auto filename = backup.filename();
    const auto old_parent = canonical.parent_path();
    int dir_fd;
    do {
        dir_fd = ::open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    } while (dir_fd == -1 && errno == EINTR);
    OwnedDescriptor directory(dir_fd);
    failure.target = WriteTarget::backup_directory;
    if (dir_fd == -1)
        return {errno, std::generic_category()};
    struct stat directory_identity{};
    if (const auto error = file_status(dir_fd, directory_identity))
        return error;
    if (!canonical.empty() && filename == recovery_name(canonical)) {
        struct stat original_directory{};
        if (const auto error = status_at(AT_FDCWD, old_parent.c_str(), 0, original_directory))
            return error;
        if (same_file(directory_identity, original_directory))
            return std::make_error_code(std::errc::invalid_argument);
    }
    failure.target = WriteTarget::backup;
    struct stat existing{};
    const auto existing_error = status_at(dir_fd, filename.c_str(), AT_SYMLINK_NOFOLLOW, existing);
    if (!existing_error) {
        if (same_file(existing, baseline) ||
            (S_ISLNK(existing.st_mode) && !status_at(dir_fd, filename.c_str(), 0, existing) && same_file(existing, baseline)))
            return std::make_error_code(std::errc::invalid_argument);
        return std::make_error_code(std::errc::file_exists);
    }
    if (existing_error != std::errc::no_such_file_or_directory)
        return existing_error;

    failure.stage = WriteStage::backup_source_flush;
    failure.target = WriteTarget::original;
    if (const auto error = flush_file(original_fd))
        return error;
    failure.stage = WriteStage::backup;
    failure.target = WriteTarget::backup;

    const auto check_parent = [&]() noexcept -> std::error_code {
        struct stat observed{};
        if (const auto error = status_at(AT_FDCWD, parent.c_str(), 0, observed))
            return error == std::errc::no_such_file_or_directory ? make_error_code(FileError::file_changed) : error;
        return same_file(directory_identity, observed) ? std::error_code{} : make_error_code(FileError::file_changed);
    };

    for (const bool named : {false, true}) {
        std::array<char, 72> temporary{};
        int fd = -1;
        if (named) {
            if (const auto error = check_named_staging_directory(dir_fd)) {
                failure.target = WriteTarget::backup_directory;
                return error;
            }
            static std::atomic<unsigned long long> sequence{0};
            for (unsigned attempt = 0; attempt < 64; ++attempt) {
                std::snprintf(temporary.data(), temporary.size(), ".mapped-file-io-backup-%ld.%llu",
                              static_cast<long>(::getpid()), sequence.fetch_add(1, std::memory_order_relaxed));
                if (filename.native() == temporary.data())
                    continue;
                do {
                    fd = ::openat(dir_fd, temporary.data(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
                } while (fd == -1 && errno == EINTR);
                if (fd != -1 || errno != EEXIST)
                    break;
            }
        } else {
#if defined(O_TMPFILE) && defined(AT_EMPTY_PATH)
            do {
                fd = ::openat(dir_fd, ".", O_WRONLY | O_CLOEXEC | O_TMPFILE, 0600);
            } while (fd == -1 && errno == EINTR);
            if (fd == -1 && publication_unavailable({errno, std::generic_category()}))
                continue;
#else
            continue;
#endif
        }
        if (fd == -1)
            return {errno, std::generic_category()};
        OwnedDescriptor staged(fd);
        struct stat captured{};
        auto error = file_status(fd, captured);
        const bool captured_identity = !error;
        bool temporary_remains = named;
        const auto cleanup_temporary = [&]() noexcept -> std::error_code {
            if (!temporary_remains || !captured_identity)
                return {};
            temporary_remains = false;
            int result;
            do {
                if (const auto access_error = check_named_staging_directory(dir_fd))
                    return access_error;
                struct stat observed{};
                if (const auto status_error = status_at(dir_fd, temporary.data(), AT_SYMLINK_NOFOLLOW, observed))
                    return status_error;
                if (!same_file(captured, observed))
                    return FileError::file_changed;
                result = ::unlinkat(dir_fd, temporary.data(), 0);
            } while (result == -1 && errno == EINTR);
            return result == -1 ? std::error_code(errno, std::generic_category()) : std::error_code{};
        };
        for (std::int64_t at = 0; !error && at < baseline.st_size;) {
            const auto count = static_cast<std::size_t>(std::min(baseline.st_size - at, static_cast<std::int64_t>(scratch.size())));
            ExactTransfer transfer;
            error = pread_exact(original_fd, scratch.data(), at, count, &transfer);
            if (error) {
                failure.target = WriteTarget::original;
            } else {
                transfer = pwrite_exact(fd, scratch.first(count), at);
                error = transfer.error;
            }
            if (error) {
                const auto offset = at + static_cast<std::int64_t>(transfer.done);
                failure.operation_offset = offset;
                failure.failed_range = WriteRange{offset, offset + static_cast<std::int64_t>(transfer.attempted)};
            }
            at += static_cast<std::int64_t>(count);
        }
        if (!error)
            error = file_status(fd, captured);
        if (!error && captured.st_size != baseline.st_size)
            error = std::make_error_code(std::errc::io_error);
        if (!error)
            error = flush_file(fd);
        if (!error) {
            error = check_baseline(original_fd, baseline);
            if (error)
                failure.target = WriteTarget::original;
        }
        if (!error && named)
            error = verify_snapshot_entry(dir_fd, temporary.data(), captured);
        if (!error) {
            error = check_parent();
            if (error)
                failure.target = WriteTarget::backup_directory;
        }
        if (!error) {
#ifdef MAPPED_FILE_IO_TEST_BACKUP_PUBLICATION_GATE
            testing::backup_publication_gate();
#endif
            error = publish_snapshot(fd, dir_fd, named ? temporary.data() : nullptr, filename.c_str(),
                                     captured, temporary_remains);
            if (!error)
                failure.backup = BackupState::published_unconfirmed;
            else if (!named && publication_unavailable(error)) {
                if (const auto close_error = staged.close())
                    return close_error;
                continue;
            }
        }
        if (const auto cleanup = cleanup_temporary()) {
            failure.cleanup_error = cleanup;
            if (!error)
                error = cleanup;
        }
        if (failure.backup == BackupState::published_unconfirmed) {
            const auto directory_flush = flush_file(dir_fd);
            const auto parent_error = check_parent();
            const auto published_error = verify_snapshot_entry(dir_fd, filename.c_str(), captured);
            if (parent_error || published_error)
                failure.backup = BackupState::path_changed;
            else if (!directory_flush)
                failure.backup = BackupState::durable;
            if (!error) {
                error = directory_flush ? directory_flush : (parent_error ? parent_error : published_error);
                if (directory_flush || parent_error)
                    failure.target = WriteTarget::backup_directory;
            }
        }
        const auto file_close = staged.close();
        const auto directory_close = directory.close();
        if (const auto close_error = file_close ? file_close : directory_close) {
            if (!failure.cleanup_error)
                failure.cleanup_error = close_error;
            if (!error) {
                failure.target = file_close ? WriteTarget::backup : WriteTarget::backup_directory;
                error = close_error;
            }
        }
        return error;
    }
    return std::make_error_code(std::errc::operation_not_supported);
}

// Replacing a supplied backup is safe only while the original remains intact.
// Flush the complete copy and hold its lease/lock through original finalization.
// Its pathname and directory-entry durability are the caller's responsibility.
[[nodiscard]] std::error_code copy_descriptor_backup(int original_fd, const struct stat &baseline,
        const FilePool::Lease &backup, std::span<std::byte> scratch, WriteFailure &failure) {
    failure.stage = WriteStage::backup;
    failure.target = WriteTarget::backup;
    struct stat captured{};
    if (auto ec = file_status(backup.fd(), captured)) return ec;
    const auto old_size = captured.st_size;
    if (!S_ISREG(captured.st_mode) || same_file(captured, baseline))
        return std::make_error_code(std::errc::invalid_argument);
    if (FileIdentity{captured.st_dev, captured.st_ino} != backup.identity())
        return FileError::file_changed;
    failure.target = WriteTarget::original;
    if (auto ec = check_baseline(original_fd, baseline)) return ec;
    failure.stage = WriteStage::backup_source_flush;
    if (auto ec = flush_file(original_fd)) return ec;
    failure.stage = WriteStage::backup;
    failure.target = WriteTarget::backup;
    for (std::int64_t at = 0; at < baseline.st_size;) {
        const auto count = static_cast<std::size_t>(std::min(
            baseline.st_size - at, static_cast<std::int64_t>(scratch.size())));
        ExactTransfer transfer;
        auto ec = pread_exact(original_fd, scratch.data(), at, count, &transfer);
        if (ec) {
            failure.target = WriteTarget::original;
        } else {
            transfer = pwrite_exact(backup.fd(), scratch.first(count), at);
            ec = transfer.error;
        }
        if (ec) {
            const auto offset = at + static_cast<std::int64_t>(transfer.done);
            failure.operation_offset = offset;
            failure.failed_range = WriteRange{offset, offset + static_cast<std::int64_t>(transfer.attempted)};
            return ec;
        }
        at += static_cast<std::int64_t>(count);
    }
    // Remove the old suffix only after the complete new prefix was copied.
    if (captured.st_size > baseline.st_size) {
        int result;
        do { result = ::ftruncate(backup.fd(), baseline.st_size); }
        while (result == -1 && errno == EINTR);
        if (result == -1) return {errno, std::generic_category()};
    }
    struct stat observed{};
    if (auto ec = file_status(backup.fd(), observed)) return ec;
    if (!same_file(captured, observed) || observed.st_size != baseline.st_size)
        return FileError::file_changed;
    if (auto ec = flush_file(backup.fd())) return ec;
    // Recheck the open destination after flushing, without relying on a pathname.
    if (auto ec = check_file_identity(backup, &observed)) return ec;
    if (observed.st_size != baseline.st_size) return FileError::file_changed;
    failure.target = WriteTarget::original;
    if (auto ec = check_baseline(original_fd, baseline)) return ec;
    // For an fd this confirms file contents, not directory-entry durability.
    failure.backup = BackupState::durable;
    if (old_size != baseline.st_size)
        invalidate_read_mapping(backup);
    return {};
}

// Mutation diagnostics
void record_affected(WriteFailure &failure, WriteRange range) noexcept {
    for (std::size_t i = 0; i < failure.affected_count;) {
        const auto previous = failure.affected[i];
        if (previous.end < range.begin || range.end < previous.begin) {
            ++i;
            continue;
        }
        range.begin = std::min(range.begin, previous.begin);
        range.end = std::max(range.end, previous.end);
        failure.affected[i] = failure.affected[--failure.affected_count];
    }
    if (failure.affected_count == failure.affected.size()) {
        for (const auto &previous : failure.affected) {
            range.begin = std::min(range.begin, previous.begin);
            range.end = std::max(range.end, previous.end);
        }
        failure.affected_count = 0;
        failure.approximate = true;
    }
    failure.affected[failure.affected_count++] = range;
    failure.original_may_have_changed = true;
}

[[nodiscard]] std::error_code resize_file(int fd, std::int64_t from, std::int64_t to,
                                           WriteFailure &failure) noexcept {
    int result;
    do {
        result = ::ftruncate(fd, static_cast<off_t>(to));
    } while (result == -1 && errno == EINTR);
    if (result == -1) {
        const std::error_code error(errno, std::generic_category());
        failure.stage = WriteStage::resize;
        failure.operation_offset = to;
        struct stat observed{};
        if (file_status(fd, observed)) {
            record_affected(failure, {std::min(from, to), std::max(from, to)});
            failure.approximate = true;
        } else if (observed.st_size != from) {
            record_affected(failure, {std::min<std::int64_t>(from, observed.st_size),
                                      std::max<std::int64_t>(from, observed.st_size)});
            failure.original_truncated = observed.st_size < from;
        }
        return error;
    }
    record_affected(failure, {std::min(from, to), std::max(from, to)});
    failure.original_truncated = to < from;
    return {};
}

// Staged mapped writes
// The writer planner has resolved original-coordinate edits into disjoint output ranges.
// Scratch offsets group those ranges into a single byte-balanced copy for the workers.
struct StagedPiece {
    std::size_t output, scratch, size;
    const std::byte *payload;
    std::optional<std::size_t> original;
};

struct StagedLayout {
    std::array<StagedPiece, 1> single{};
    std::vector<StagedPiece> multiple;
    const bool inline_piece;
    std::size_t dirty = 0;

    explicit StagedLayout(std::size_t count) : inline_piece(count == 1) {
        if (count > 1) multiple.reserve(count);
    }

    // Construct the view from this object's storage, including after a move.
    [[nodiscard]] std::span<const StagedPiece> pieces() const noexcept {
        return inline_piece ? std::span<const StagedPiece>(single) : multiple;
    }

    void append(std::int64_t output, std::size_t length, const std::byte *payload,
                std::optional<std::size_t> original) {
        const StagedPiece piece{static_cast<std::size_t>(output), dirty, length, payload, original};
        if (inline_piece) single[0] = piece;
        else multiple.push_back(piece);
        dirty += length;
    }
};

StagedLayout staged_layout(const WritePlan &plan) {
    const auto operations = plan.operations();
    constexpr auto max_count = std::numeric_limits<std::size_t>::max();
    if (plan.moves.size() > max_count - operations.size() ||
        plan.zeroes.size() > max_count - operations.size() - plan.moves.size())
        throw std::length_error("Too many staged pieces");
    StagedLayout layout(operations.size() + plan.moves.size() + plan.zeroes.size());
    for (const auto &op : operations)
        layout.append(op.offset, op.source.size(), op.source.data(), {});
    for (const auto &move : plan.moves)
        layout.append(move.destination, static_cast<std::size_t>(move.size), nullptr,
                      static_cast<std::size_t>(move.source));
    for (const auto &range : plan.zeroes)
        layout.append(range.begin, static_cast<std::size_t>(range.end - range.begin), nullptr, {});
    return layout;
}

enum class CopyPhase { gather, publish };

template<CopyPhase phase>
std::error_code copy_staged_pieces(const StagedLayout &layout, std::byte *scratch,
                                   std::span<std::byte> mapped, std::size_t workers) noexcept {
    std::array<GuardResult, tuning::staged_workers> results{};
    const auto pieces = layout.pieces();
    run_workers(workers, [&](std::size_t part, std::size_t count) noexcept {
        auto copy = [&]() noexcept {
            const auto range = worker_range(layout.dirty, count, part);
            const auto first = range.begin;
            const auto end = first + range.size;
            auto it = std::lower_bound(pieces.begin(), pieces.end(), first,
                [](const StagedPiece &p, std::size_t offset) { return p.scratch + p.size <= offset; });
            for (; it != pieces.end() && it->scratch < end; ++it) {
                const auto begin = std::max(first, it->scratch);
                const auto skip = begin - it->scratch;
                const auto size = std::min(end, it->scratch + it->size) - begin;
                if constexpr (phase == CopyPhase::publish)
                    std::memcpy(mapped.data() + it->output + skip, scratch + begin, size);
                else if (it->payload)
                    std::memcpy(scratch + begin, it->payload + skip, size);
                else if (it->original)
                    std::memcpy(scratch + begin, mapped.data() + *it->original + skip, size);
                // A zero range uses the zero-initialized bytes in anonymous scratch.
            }
        };
        results[part] = run_on_mapped_dispatcher(mapped, copy);
    });
    for (const auto &result : results) {
        if (result.error)
            return result.error;
        if (result.fault)
            return FileError::file_changed;
    }
    return {};
}

// Set up both mappings and gather before resizing or touching the original.
template<class Backup>
std::error_code execute_mapped_write(const FilePool::Lease &lease, const struct stat &baseline,
        const WritePlan &plan, Backup backup, WriteFailure &failure) {
    const auto capacity = std::max<std::int64_t>(baseline.st_size, plan.size);
    if (capacity > std::numeric_limits<std::ptrdiff_t>::max())
        return std::make_error_code(std::errc::value_too_large);
    const auto layout = staged_layout(plan);
    const auto pieces = layout.pieces();
    const auto length = static_cast<std::size_t>(capacity);
    MappedRegion scratch(layout.dirty);
    MappedRegion target(length);
    if (layout.dirty != 0) {
        scratch.address = ::mmap(nullptr, scratch.length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (scratch.address == MAP_FAILED)
            return {errno, std::generic_category()};
        target.address = ::mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, lease.fd(), 0);
        if (target.address == MAP_FAILED)
            return {errno, std::generic_category()};
        if (auto error = ensure_mapped_handler_installed())
            return error;
    }

    std::size_t workers = 1;
    constexpr std::array thresholds{tuning::parallel_overwrite_bytes, tuning::parallel_mixed_bytes};
    const auto threshold = thresholds[static_cast<std::size_t>(plan.mixed)];
    if (!pieces.empty() && !in_worker_team && layout.dirty >= threshold &&
        layout.dirty / pieces.size() >= tuning::minimum_bytes_per_piece)
        workers = tuning::staged_workers;
    auto *temp = static_cast<std::byte *>(scratch.address);
    const auto bytes = layout.dirty ? std::span(static_cast<std::byte *>(target.address), length)
                                    : std::span<std::byte>{};
    failure.stage = WriteStage::read_original;
    if (layout.dirty) {
        if (auto error = copy_staged_pieces<CopyPhase::gather>(layout, temp, bytes, workers))
            return error;
    }
    if (auto error = backup())
        return error;
    if (auto error = check_baseline(lease.fd(), baseline))
        return error;
    if (auto error = check_file_identity(lease))
        return error;
    if (plan.size > baseline.st_size) {
        if (auto error = resize_file(lease.fd(), baseline.st_size, plan.size, failure))
            return error;
    }
    failure.stage = WriteStage::write;
    for (const auto &piece : pieces)
        record_affected(failure, {static_cast<std::int64_t>(piece.output),
                                  static_cast<std::int64_t>(piece.output + piece.size)});
    if (layout.dirty) {
        if (auto error = copy_staged_pieces<CopyPhase::publish>(layout, temp, bytes, workers)) {
            failure.approximate = true;
            return error;
        }
    }
    if (auto error = target.unmap())
        return error;
    if (plan.size < baseline.st_size) {
        // A truncate here would hide a shrink that occurred during publication.
        struct stat current{};
        if (auto error = file_status(lease.fd(), current))
            return error;
        if (current.st_size != baseline.st_size) {
            failure.approximate = failure.original_may_have_changed;
            return FileError::file_changed;
        }
        if (auto error = resize_file(lease.fd(), baseline.st_size, plan.size, failure))
            return error;
    }
    return std::error_code{};
}

// Admission and finalization are shared by ordinary edits and atomic overwrite.
// The work callback runs under the original's exclusive lock.
template<class File, class Work>
std::error_code with_write_file(File target, WriteFailure &failure, Work work) {
    failure.stage = WriteStage::acquire;
    failure.target = WriteTarget::original;
    auto lease = acquire_file(target, FileAccess::read_write);
    if (!lease)
        return lease.error();
    if (auto error = check_cross_image_admission()) return error;
    const auto &path = lease->path;
    const std::lock_guard serialize(lease->owner->writer_mutex);
    WriteFileLock lock(*lease);
    if (auto error = lock.lock())
        return error;
    auto error = as_error_code([&]() -> std::error_code {
        struct stat baseline{};
        if (auto ec = check_file_identity(*lease, &baseline)) return ec;
        failure.starting_size = baseline.st_size;
        std::filesystem::path canonical;
        if (!lease->borrowed()) {
            std::error_code ec;
            canonical = std::filesystem::canonical(path, ec);
            if (ec) return ec;
            if (auto identity = check_path_identity(canonical, lease->identity())) return identity;
            if (auto recovery = check_recovery_file(canonical)) return recovery;
        }
        failure.stage = WriteStage::planning;
        if (auto result = work(path, *lease, baseline, canonical))
            return result;
        failure.stage = WriteStage::flush;
        if (auto result = flush_file(lease->fd()))
            return result;
        failure.original_flushed = true;
        failure.stage = WriteStage::finalization;
        struct stat final_status{};
        if (auto result = check_file_identity(*lease, &final_status))
            return result;
        // A store beyond EOF in the last page can succeed without raising SIGBUS.
        if (final_status.st_size != failure.attempted_size) {
            failure.approximate = failure.original_may_have_changed;
            return FileError::file_changed;
        }
        if (final_status.st_size != baseline.st_size)
            invalidate_read_mapping(*lease);
        return {};
    });
    if (auto cleanup = lock.unlock()) {
        if (!failure.cleanup_error)
            failure.cleanup_error = cleanup;
        if (!error) {
            failure.stage = WriteStage::finalization;
            error = cleanup;
        }
    }
    return error;
}

template<class File>
[[nodiscard]] std::error_code write_requests(File target,
        std::span<const WriteRequest> requests, std::optional<std::string_view> backup_path,
        WriteFailure *diagnostic, std::optional<int> backup_fd = std::nullopt) noexcept {
    WriteFailure failure;
    if (backup_path || backup_fd)
        failure.backup = BackupState::not_published;
    std::optional<FilePool::Lease> backup_lease;
    std::unique_lock<std::mutex> backup_writer;
    std::optional<WriteFileLock> backup_lock;
    failure.cause = as_error_code([&]() -> std::error_code {
        if (mapped_guard_active_on_thread())
            return std::make_error_code(std::errc::operation_in_progress);
        if constexpr (!std::is_same_v<File, int>) {
            if (!valid_path_form(target)) return std::make_error_code(std::errc::invalid_argument);
        } else {
            if (target < 0) return std::make_error_code(std::errc::bad_file_descriptor);
        }
        if (backup_path && !valid_backup_path_form(*backup_path))
            return std::make_error_code(std::errc::invalid_argument);
        if (backup_fd && *backup_fd < 0)
            return std::make_error_code(std::errc::bad_file_descriptor);
        std::size_t effective = 0;
        if (auto error = validate_write_requests(requests, effective, failure))
            return error;
        if (!effective)
            return {};
        return with_write_file(target, failure,
            [&](const auto &original, const auto &lease, const auto &baseline,
                const auto &canonical) -> std::error_code {
                WritePlan plan;
                const bool mixed = std::ranges::any_of(requests, [](const WriteRequest &r) {
                    return r.kind != EditKind::overwrite && edit_size(r) != 0;
                });
                if (mixed) {
                    if (auto error = plan_mixed_layout(requests, baseline.st_size, plan, failure))
                        return error;
                } else {
                    plan_writes(requests, effective, baseline.st_size, plan);
                }
                failure.attempted_size = plan.size;
                if (backup_fd) {
                    failure.stage = WriteStage::backup;
                    failure.target = WriteTarget::backup;
                    struct stat destination{};
                    if (auto ec = file_status(*backup_fd, destination)) return ec;
                    if (same_file(destination, baseline))
                        return std::make_error_code(std::errc::invalid_argument);
                    // Never wait for a second file while holding the original's lock.
                    auto acquired = FilePool::shared().acquire(*backup_fd, FileAccess::write, false);
                    if (!acquired) return acquired.error();
                    backup_lease.emplace(std::move(*acquired));
                    if (backup_lease->identity() == lease.identity())
                        return std::make_error_code(std::errc::invalid_argument);
                    backup_writer = std::unique_lock(backup_lease->owner->writer_mutex, std::try_to_lock);
                    if (!backup_writer.owns_lock())
                        return std::make_error_code(std::errc::resource_unavailable_try_again);
                    backup_lock.emplace(*backup_lease);
                    if (auto ec = backup_lock->lock(false)) return ec;
                    failure.stage = WriteStage::planning;
                    failure.target = WriteTarget::original;
                }
                const auto backup = [&]() -> std::error_code {
                    if (!backup_path && !backup_fd)
                        return {};
                    // A relative backup path needs a location hint only; it does
                    // not make a borrowed original subject to pathname validation.
                    auto backup_original = original;
                    if (backup_path && lease.borrowed() && std::filesystem::path(*backup_path).is_relative()) {
                        auto hint = descriptor_path(lease.fd());
                        if (!hint) return hint.error();
                        backup_original = std::move(*hint);
                    }
                    auto &buffer = lease.owner->backup_scratch;
                    if (!buffer) buffer.reset(new std::byte[WriteTuning::backup_copy_chunk_bytes]);
                    const std::span<std::byte> scratch(buffer.get(), WriteTuning::backup_copy_chunk_bytes);
                    const auto error = backup_lease
                        ? copy_descriptor_backup(lease.fd(), baseline, *backup_lease, scratch, failure)
                        : create_backup_snapshot(lease.fd(), baseline, backup_original, canonical,
                                                 *backup_path, scratch, failure);
                    if (error) return error;
                    failure.stage = WriteStage::planning;
                    failure.target = WriteTarget::original;
                    return {};
                };
                return execute_mapped_write(lease, baseline, plan, backup, failure);
            });
    });
    if (backup_lock) {
        if (const auto cleanup = backup_lock->unlock()) {
            if (!failure.cleanup_error) failure.cleanup_error = cleanup;
            if (!failure.cause) {
                failure.cause = cleanup;
                failure.stage = WriteStage::finalization;
                failure.target = WriteTarget::backup;
            }
        }
    }
    if (diagnostic)
        *diagnostic = failure.cause ? failure : WriteFailure{};
    return failure.cause && failure.original_may_have_changed
        ? make_error_code(FileError::partial_write) : failure.cause;
}

} // namespace

//endregion Mapped writes

//region Atomic overwrite

namespace {

[[nodiscard]] constexpr std::size_t atomic_width(std::int64_t offset, std::size_t size) noexcept {
    if (size <= 4 - static_cast<std::size_t>(offset & 3))
        return 4;
    if (size <= 8 - static_cast<std::size_t>(offset & 7))
        return 8;
    return 0;
}

// Supported native mappings still require lock-free words and compatible alignment.
#if (defined(__linux__) || defined(__APPLE__)) && (defined(__aarch64__) || defined(__x86_64__)) && !defined(MAPPED_FILE_IO_DISABLE_ATOMICS)
constexpr bool atomic_supported = std::atomic_ref<std::uint32_t>::is_always_lock_free &&
                                  std::atomic_ref<std::uint64_t>::is_always_lock_free &&
                                  std::atomic_ref<std::uint32_t>::required_alignment <= 4 &&
                                  std::atomic_ref<std::uint64_t>::required_alignment <= 8;
#else
constexpr bool atomic_supported = false;
#endif

template<class Word>
void store_atomic_word(void *address, MappedFileBytes payload, std::size_t within) noexcept {
    // memmove implicitly creates the scalar object without changing its bytes.
    // A self move permits overlap and is optimized away on our supported targets.
    // The exclusive file lock excludes cooperating accesses during its lifetime.
    auto *word = static_cast<Word *>(std::memmove(address, address, sizeof(Word)));
    const std::atomic_ref<Word> reference(*word);
    static_assert(std::is_trivially_destructible_v<decltype(reference)>);
    Word value = reference.load(std::memory_order_relaxed);
    std::array<std::byte, sizeof(Word)> bytes;
    std::memcpy(bytes.data(), &value, sizeof(value));
    std::memcpy(bytes.data() + within, payload.data(), payload.size());
    std::memcpy(&value, bytes.data(), sizeof(value));
    reference.store(value, std::memory_order_release);
}

template<class File>
std::error_code atomic_request(File target, MappedFileBytes payload,
                              std::int64_t offset, WriteFailure &failure) {
    if (mapped_guard_active_on_thread())
        return std::make_error_code(std::errc::operation_in_progress);
    if constexpr (std::is_same_v<File, int>) {
        if (target < 0) return std::make_error_code(std::errc::bad_file_descriptor);
    } else {
        if (!valid_path_form(target)) return std::make_error_code(std::errc::invalid_argument);
    }
    if (offset < 0)
        return std::make_error_code(std::errc::invalid_argument);
    if (payload.empty())
        return {};
    if (payload.size() > 8)
        return std::make_error_code(std::errc::invalid_argument);
    if (payload.size() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - offset))
        return std::make_error_code(std::errc::value_too_large);
    const auto width = atomic_width(offset, payload.size());
    if (!width)
        return std::make_error_code(std::errc::invalid_argument);
    const auto base = offset - offset % static_cast<std::int64_t>(width);
    if (base > std::numeric_limits<std::int64_t>::max() - static_cast<std::int64_t>(width))
        return std::make_error_code(std::errc::value_too_large);

    return with_write_file(target, failure,
        [&](const auto &, const auto &lease, const auto &baseline,
            const auto &) -> std::error_code {
            if constexpr (!atomic_supported)
                return std::make_error_code(std::errc::operation_not_supported);
            const auto page_size = ::sysconf(_SC_PAGESIZE);
            if (page_size < 8 || !std::has_single_bit(static_cast<unsigned long>(page_size)))
                return std::make_error_code(std::errc::operation_not_supported);
            const auto page = base - base % page_size;
            if (base - page > page_size - static_cast<std::int64_t>(width))
                return std::make_error_code(std::errc::invalid_argument);
            const auto end = base + static_cast<std::int64_t>(width);
            const auto size = std::max<std::int64_t>(baseline.st_size, end);
            failure.attempted_size = size;
            if (auto error = check_mapped_signal_mask())
                return error;
            if (auto error = ensure_mapped_handler_installed())
                return error;
            // Copy the borrowed payload before changing the file or its size.
            std::array<std::byte, 8> saved{};
            std::memcpy(saved.data(), payload.data(), payload.size());
            MappedRegion mapping(static_cast<std::size_t>(std::min<std::int64_t>(page_size, size - page)));
            failure.stage = WriteStage::atomic_mapping;
            mapping.address = ::mmap(nullptr, mapping.length, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, lease.fd(), static_cast<off_t>(page));
            if (mapping.address == MAP_FAILED)
                return {errno, std::generic_category()};
            auto *address = static_cast<std::byte *>(mapping.address) + (base - page);
            const auto alignment = width == 4 ? std::atomic_ref<std::uint32_t>::required_alignment
                                               : std::atomic_ref<std::uint64_t>::required_alignment;
            if (reinterpret_cast<std::uintptr_t>(address) % alignment != 0)
                return std::make_error_code(std::errc::operation_not_supported);
            if (auto error = check_baseline(lease.fd(), baseline))
                return error;
            if (auto error = check_file_identity(lease))
                return error;
            if (size > baseline.st_size) {
                if (auto error = resize_file(lease.fd(), baseline.st_size, size, failure))
                    return error;
            }
            failure.stage = WriteStage::atomic_store;
            std::error_code error;
#ifdef MAPPED_FILE_IO_TEST_ATOMIC_HOOKS
            error = {testing::atomic_checkpoint(0, false), std::generic_category()};
#endif
            if (!error) {
                const auto bytes = std::span(saved).first(payload.size());
                auto publish = [&]() noexcept {
                    if constexpr (atomic_supported) {
                        if (width == 4)
                            store_atomic_word<std::uint32_t>(address, bytes, static_cast<std::size_t>(offset - base));
                        else
                            store_atomic_word<std::uint64_t>(address, bytes, static_cast<std::size_t>(offset - base));
                    }
                };
                const auto result = run_on_mapped_dispatcher({address, width}, publish);
                error = result.error;
                if (!result.error)
                    record_affected(failure, {base, end});
                if (result.fault) {
                    error = FileError::file_changed;
                    failure.approximate = true;
                }
#ifdef MAPPED_FILE_IO_TEST_ATOMIC_HOOKS
                if (!error)
                    error = {testing::atomic_checkpoint(0, true), std::generic_category()};
#endif
            }
            if (error) {
                failure.request_index = 0;
                failure.original_request_offset = offset;
                failure.operation_offset = offset;
                failure.failed_range = WriteRange{offset, offset + static_cast<std::int64_t>(payload.size())};
            }
            if (auto cleanup = mapping.unmap()) {
                failure.cleanup_error = cleanup;
                if (!error) {
                    failure.stage = WriteStage::atomic_mapping;
                    error = cleanup;
                }
            }
            return error;
        });
}

} // namespace

// Immediate, separate from both batches. No whole-batch or power-loss atomicity.
std::error_code atomic_overwrite(
        std::string_view path, MappedFileBytes bytes, std::int64_t offset) noexcept {
    WriteFailure failure;
    failure.cause = as_error_code([&] { return atomic_request(path, bytes, offset, failure); });
    return failure.cause && failure.original_may_have_changed
        ? make_error_code(FileError::partial_write) : failure.cause;
}

// An actual int selects the fd overload; {} retains the old empty-path rejection.
template<class File> requires std::is_same_v<File, int>
std::error_code atomic_overwrite(
        File fd, MappedFileBytes bytes, std::int64_t offset) noexcept {
    WriteFailure failure;
    failure.cause = as_error_code([&] { return atomic_request(fd, bytes, offset, failure); });
    return failure.cause && failure.original_may_have_changed
        ? make_error_code(FileError::partial_write) : failure.cause;
}

//endregion Atomic overwrite

//region Batch submission API

namespace {
template<class File>
std::error_code read_batch(File file, const ReadBatch &batch, ReadHint hint) noexcept {
    if (const auto error = batch.error()) return error;
    return as_error_code([&]() -> std::error_code {
        if (mapped_guard_active_on_thread())
            return std::make_error_code(std::errc::operation_in_progress);
        if (hint != ReadHint::none && hint != ReadHint::compute_heavy)
            return std::make_error_code(std::errc::invalid_argument);
        if constexpr (!std::is_same_v<File, int>) {
            if (!valid_path_form(file)) return std::make_error_code(std::errc::invalid_argument);
        } else {
            if (file < 0) return std::make_error_code(std::errc::bad_file_descriptor);
        }
        const auto jobs = batch.requests();
        for (const auto &job : jobs)
            if (!job || !job->valid()) return std::make_error_code(std::errc::invalid_argument);
        if (jobs.empty()) return {};
        return with_read_mapping(file, [&](MappedFileBytes bytes) { return run_read_attempt(bytes, jobs, hint); });
    });
}
template<class File>
std::error_code write_batch(File file, const WriteBatch &batch,
        std::optional<std::string_view> backup_path, WriteFailure *failure,
        std::optional<int> backup_fd = std::nullopt) noexcept {
    if (const auto error = batch.error()) {
        if (failure) {
            *failure = {};
            failure->cause = error;
            if (backup_path || backup_fd) failure->backup = BackupState::not_published;
        }
        return error;
    }
    return write_requests(file, batch.requests(), backup_path, failure, backup_fd);
}
} // namespace

// Submission is synchronous and leaves the batch intact for explicit reuse.
std::error_code run(
        std::string_view path, const ReadBatch &batch, ReadHint hint) noexcept {
    return read_batch(path, batch, hint);
}
std::error_code run(
        int fd, const ReadBatch &batch, ReadHint hint) noexcept {
    return read_batch(fd, batch, hint);
}
std::error_code run(
        std::string_view path, const WriteBatch &batch,
        std::optional<std::string_view> backup_path, WriteFailure *failure) noexcept {
    return write_batch(path, batch, backup_path, failure);
}
std::error_code run(
        int fd, const WriteBatch &batch,
        std::optional<std::string_view> backup_path, WriteFailure *failure) noexcept {
    return write_batch(fd, batch, backup_path, failure);
}

// Deduce an actual int so run(file, batch, {}, failure) still means no backup.
template<class BackupFd> requires std::is_same_v<BackupFd, int>
std::error_code run(
        std::string_view path, const WriteBatch &batch, BackupFd backup_fd,
        WriteFailure *failure) noexcept {
    return write_batch(path, batch, std::nullopt, failure, backup_fd);
}
template<class BackupFd> requires std::is_same_v<BackupFd, int>
std::error_code run(
        int fd, const WriteBatch &batch, BackupFd backup_fd,
        WriteFailure *failure) noexcept {
    return write_batch(fd, batch, std::nullopt, failure, backup_fd);
}

//endregion Batch submission API

template std::error_code atomic_overwrite<int>(int, MappedFileBytes, std::int64_t) noexcept;
template std::error_code run<int>(std::string_view, const WriteBatch &, int, WriteFailure *) noexcept;
template std::error_code run<int>(int, const WriteBatch &, int, WriteFailure *) noexcept;

} // namespace mapped_file_io

#ifdef MAPPED_FILE_IO_TEST_ACCESS
#include MAPPED_FILE_IO_TEST_ACCESS
#endif
