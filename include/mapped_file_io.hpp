#ifndef MAPPED_FILE_IO_HPP
#define MAPPED_FILE_IO_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace mapped_file_io {

enum class FileError {
    not_regular_file = 3, unexpected_eof = 4, atomic_conflict = 5,
    file_changed = 6, partial_write = 7, recovery_required = 8,
    mapping_recovery_timed_out = 9,
};
[[nodiscard]] std::error_code make_error_code(FileError error) noexcept;

enum class ReadHint { none, compute_heavy };

using MappedFileBytes = std::span<const std::byte>;

enum class EditKind { overwrite, insert, erase };

struct WriteRequest {
    EditKind kind = EditKind::overwrite;
    std::int64_t file_offset = 0;
    std::span<const std::byte> source{};
    std::size_t erase_count = 0;
};

enum class WriteStage {
    validation, acquire, planning, backup_source_flush, backup, read_original, resize,
    write, atomic_mapping, atomic_store, writeback, flush, finalization,
};

enum class WriteTarget { none, original, backup, backup_directory };

enum class BackupState {
    not_requested, not_published, published_unconfirmed, durable, path_changed,
};

struct WriteRange {
    std::int64_t begin = 0;
    std::int64_t end = 0;
};

struct WriteFailure {
    std::error_code cause{};
    std::error_code cleanup_error{};
    WriteStage stage = WriteStage::validation;
    WriteTarget target = WriteTarget::none;
    std::optional<std::size_t> request_index{};
    std::optional<std::int64_t> original_request_offset{};
    std::optional<std::int64_t> operation_offset{};
    std::optional<WriteRange> failed_range{};
    std::array<WriteRange, 4> affected{};
    std::size_t affected_count = 0;
    bool approximate = false;
    bool original_may_have_changed = false;
    bool original_flushed = false;
    bool original_truncated = false;
    std::optional<std::int64_t> starting_size{};
    std::optional<std::int64_t> attempted_size{};
    BackupState backup = BackupState::not_requested;
};

namespace detail {

template<class Call>
std::error_code as_error_code(Call &&call) noexcept {
    try {
        return call();
    } catch (const std::bad_alloc &) {
        return std::make_error_code(std::errc::not_enough_memory);
    } catch (const std::length_error &) {
        return std::make_error_code(std::errc::value_too_large);
    } catch (const std::system_error &error) {
        return error.code();
    } catch (...) {
        return std::make_error_code(std::errc::io_error);
    }
}

struct ReadJob {
    // Jobs are placement-constructed in their batch arena. unique_ptr still runs
    // the virtual destructor; the arena releases storage after every job dies.
    static void *operator new(std::size_t) = delete;
    static void operator delete(void *) noexcept {}
    virtual ~ReadJob() = default;
    virtual bool valid() const noexcept = 0;
    virtual std::error_code invoke(MappedFileBytes) noexcept = 0;
};

// Value arguments are copied from mutable tuple entries inside the checkpoint.
// Neither that copy nor recovery may require cleanup.
template<class Param, class Arg>
constexpr bool valid_job_argument = std::is_lvalue_reference_v<Param>
    ? std::is_lvalue_reference_v<Arg> &&
          std::is_convertible_v<std::remove_reference_t<Arg> *, std::remove_reference_t<Param> *>
    : !std::is_reference_v<Param> && std::is_constructible_v<Param, Arg> &&
          std::is_trivially_copy_constructible_v<Param> &&
          std::is_trivially_constructible_v<Param, Param&> && std::is_trivially_destructible_v<Param>;

template<class Signature> struct ReadSignature {};
template<class... P>
struct ReadSignature<std::error_code (*)(MappedFileBytes, P...) noexcept> {
    using Params = std::tuple<P...>;
    template<class... Args>
    static consteval bool accepts() {
        if constexpr (sizeof...(P) != sizeof...(Args))
            return false;
        else
            return (valid_job_argument<P, Args> && ...);
    }
};
template<class C, class... P>
struct ReadSignature<std::error_code (C::*)(MappedFileBytes, P...) const noexcept>
    : ReadSignature<std::error_code (*)(MappedFileBytes, P...) noexcept> {};
template<class C, class... P>
struct ReadSignature<std::error_code (C::*)(MappedFileBytes, P...) noexcept>
    : ReadSignature<std::error_code (*)(MappedFileBytes, P...) noexcept> {};
template<class F> requires requires { &F::operator(); }
struct ReadSignature<F> : ReadSignature<decltype(&F::operator())> {};

template<class F>
struct BoundReadJob final : ReadJob {
    F function;
    typename ReadSignature<F>::Params arguments;
    template<class Fn, class... Args>
    explicit BoundReadJob(Fn &&fn, Args&&... args)
        : function(std::forward<Fn>(fn)), arguments(std::forward<Args>(args)...) {}
    bool valid() const noexcept override {
        if constexpr (std::is_pointer_v<F>)
            return function != nullptr;
        else
            return true;
    }
    std::error_code invoke(MappedFileBytes bytes) noexcept override {
        return std::apply([&](auto&... args) { return function(bytes, args...); }, arguments);
    }
};

// Stable arena blocks let batches grow or move without moving their callables.
// clear() rewinds blocks only after job destructors run; oversized/overaligned
// jobs use larger aligned blocks, without a fixed job or storage limit.
class ReadJobStorage {
    struct Block;
    Block *first_ = nullptr, *last_ = nullptr, *current_ = nullptr;
    void release() noexcept;
public:
    ReadJobStorage() noexcept = default;
    ReadJobStorage(const ReadJobStorage &) = delete;
    ReadJobStorage &operator=(const ReadJobStorage &) = delete;
    ReadJobStorage(ReadJobStorage &&other) noexcept;
    ReadJobStorage &operator=(ReadJobStorage &&other) noexcept;
    ~ReadJobStorage();

    void rewind() noexcept;
    void *allocate(std::size_t size, std::size_t alignment);
};

} // namespace detail

// Caller-owned batches borrow reference arguments and payload spans through execution.
// Keep the first construction failure until clear(); submission rejects the whole batch.
class ReadBatch {
    // Member order destroys jobs before their arena.
    detail::ReadJobStorage storage_;
    std::vector<std::unique_ptr<detail::ReadJob>> jobs_;
    std::error_code error_{};
public:
    ReadBatch() noexcept = default;
    ReadBatch(ReadBatch &&) noexcept = default;
    ReadBatch &operator=(ReadBatch &&other) noexcept;
    ReadBatch(const ReadBatch &) = delete;
    ReadBatch &operator=(const ReadBatch &) = delete;

    template<class F, class... Args>
    requires (detail::ReadSignature<std::decay_t<F>>::template accepts<Args&&...>())
    void add(F&& fn, Args&&... args) noexcept {
        if (error_) return;
        error_ = detail::as_error_code([&]() -> std::error_code {
            using Job = detail::BoundReadJob<std::decay_t<F>>;
            void *storage = storage_.allocate(sizeof(Job), alignof(Job));
            std::unique_ptr<detail::ReadJob> job(::new (storage) Job(
                std::forward<F>(fn), std::forward<Args>(args)...));
            jobs_.push_back(std::move(job));
            return {};
        });
    }
    void clear() noexcept;
    void reserve(std::size_t count) noexcept;
    [[nodiscard]] std::error_code error() const noexcept { return error_; }
    [[nodiscard]] auto requests() const noexcept { return std::span(jobs_); }
};

class WriteBatch {
    std::vector<WriteRequest> requests_;
    std::error_code error_{};

    void add(WriteRequest request) noexcept;
public:
    WriteBatch() noexcept = default;
    WriteBatch(WriteBatch &&) noexcept = default;
    WriteBatch &operator=(WriteBatch &&) noexcept = default;
    WriteBatch(const WriteBatch &other) noexcept;
    WriteBatch &operator=(const WriteBatch &other) noexcept;

    void overwrite(std::int64_t offset, MappedFileBytes bytes) noexcept;
    void insert(std::int64_t offset, MappedFileBytes bytes) noexcept;
    void erase(std::int64_t offset, std::size_t length) noexcept;
    void clear() noexcept;
    void reserve(std::size_t count) noexcept;
    [[nodiscard]] std::error_code error() const noexcept { return error_; }
    [[nodiscard]] auto requests() const noexcept { return std::span(requests_); }
};

// Batches and their borrowed arguments remain valid through synchronous submission.
[[nodiscard]] std::error_code run(std::string_view path, const ReadBatch &batch,
                                  ReadHint hint = ReadHint::none) noexcept;
[[nodiscard]] std::error_code run(std::string_view path, const WriteBatch &batch,
                                  std::optional<std::string_view> backup_path = std::nullopt,
                                  WriteFailure *failure = nullptr) noexcept;
[[nodiscard]] std::error_code atomic_overwrite(std::string_view path, MappedFileBytes bytes,
                                               std::int64_t offset) noexcept;

#ifndef _WIN32
[[nodiscard]] std::error_code run(int fd, const ReadBatch &batch,
                                  ReadHint hint = ReadHint::none) noexcept;
[[nodiscard]] std::error_code run(int fd, const WriteBatch &batch,
                                  std::optional<std::string_view> backup_path = std::nullopt,
                                  WriteFailure *failure = nullptr) noexcept;

// Only an actual int selects these overloads. {} keeps its path/optional meaning.
template<class File> requires std::is_same_v<File, int>
[[nodiscard]] std::error_code atomic_overwrite(File fd, MappedFileBytes bytes,
                                               std::int64_t offset) noexcept;
template<class BackupFd> requires std::is_same_v<BackupFd, int>
[[nodiscard]] std::error_code run(std::string_view path, const WriteBatch &batch,
                                  BackupFd backup_fd, WriteFailure *failure = nullptr) noexcept;
template<class BackupFd> requires std::is_same_v<BackupFd, int>
[[nodiscard]] std::error_code run(int fd, const WriteBatch &batch, BackupFd backup_fd,
                                  WriteFailure *failure = nullptr) noexcept;

// The POSIX backend instantiates the only permitted specialization.
extern template std::error_code atomic_overwrite<int>(int, MappedFileBytes, std::int64_t) noexcept;
extern template std::error_code run<int>(std::string_view, const WriteBatch &, int, WriteFailure *) noexcept;
extern template std::error_code run<int>(int, const WriteBatch &, int, WriteFailure *) noexcept;
#endif

} // namespace mapped_file_io

template<> struct std::is_error_code_enum<mapped_file_io::FileError> : std::true_type {};

#endif // MAPPED_FILE_IO_HPP
