#include "mapped_file_io.hpp"

#include <algorithm>
#include <limits>
#include <string>

namespace mapped_file_io {

namespace {

const char *file_error_message(const int value) noexcept {
    switch (value) {
    case static_cast<int>(FileError::not_regular_file): return "Path does not refer to a regular file";
    case static_cast<int>(FileError::unexpected_eof): return "Unexpected end of file";
    case static_cast<int>(FileError::atomic_conflict): return "Atomic write conflicts with another edit";
    case static_cast<int>(FileError::file_changed): return "File changed or was replaced";
    case static_cast<int>(FileError::partial_write): return "File may have been partially written";
    case static_cast<int>(FileError::recovery_required): return "Legacy recovery file exists";
    case static_cast<int>(FileError::mapping_recovery_timed_out): return "Mapped file recovery timed out";
        default: ;
    }
    return "Unknown file error";
}

const std::error_category &file_error_category() noexcept {
    class Category final : public std::error_category {
    public:
        [[nodiscard]] const char *name() const noexcept override { return "mapped_file_io"; }

        [[nodiscard]] std::string message(int value) const override {
            return file_error_message(value);
        }
    };

    static const Category category;
    return category;
}

} // namespace

std::error_code make_error_code(FileError error) noexcept {
    return {static_cast<int>(error), file_error_category()};
}

namespace detail {

struct ReadJobStorage::Block {
    Block *next;
    std::size_t capacity, used, alignment, offset;
    std::byte *data() noexcept { return reinterpret_cast<std::byte *>(this) + offset; }
};

void ReadJobStorage::release() noexcept {
    while (first_) {
        auto *block = first_;
        first_ = block->next;
        const auto alignment = block->alignment;
        block->~Block();
        ::operator delete(block, std::align_val_t{alignment});
    }
    last_ = current_ = nullptr;
}

ReadJobStorage::ReadJobStorage(ReadJobStorage &&other) noexcept
    : first_(std::exchange(other.first_, nullptr)), last_(std::exchange(other.last_, nullptr)),
      current_(std::exchange(other.current_, nullptr)) {}

ReadJobStorage &ReadJobStorage::operator=(ReadJobStorage &&other) noexcept {
    if (this != &other) {
        release();
        first_ = std::exchange(other.first_, nullptr);
        last_ = std::exchange(other.last_, nullptr);
        current_ = std::exchange(other.current_, nullptr);
    }
    return *this;
}

ReadJobStorage::~ReadJobStorage() { release(); }

void ReadJobStorage::rewind() noexcept {
    for (auto *block = first_; block; block = block->next) block->used = 0;
    current_ = first_;
}

void *ReadJobStorage::allocate(std::size_t size, std::size_t alignment) {
    for (auto *block = current_; block; block = block->next) {
        void *address = block->data() + block->used;
        auto space = block->capacity - block->used;
        if (std::align(alignment, size, address, space)) {
            block->used = block->capacity - space + size;
            current_ = block;
            return address;
        }
    }
    alignment = std::max(alignment, alignof(Block));
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    if (alignment - 1 > maximum - sizeof(Block))
        throw std::length_error("Read job alignment overflow");
    const auto offset = (sizeof(Block) + alignment - 1) & ~(alignment - 1);
    // Keep a fresh one-job batch small; subsequent blocks share room for jobs.
    constexpr std::size_t read_job_block_bytes = 1024;
    const auto capacity = first_ ? std::max(size, read_job_block_bytes) : size;
    if (capacity > maximum - offset)
        throw std::length_error("Read job storage overflow");
    void *storage = ::operator new(offset + capacity, std::align_val_t{alignment});
    auto *block = ::new (storage) Block{nullptr, capacity, size, alignment, offset};
    if (last_) last_->next = block;
    else first_ = block;
    last_ = current_ = block;
    return block->data();
}

} // namespace detail

ReadBatch &ReadBatch::operator=(ReadBatch &&other) noexcept {
    if (this != &other) {
        jobs_.clear();
        storage_ = std::move(other.storage_);
        jobs_ = std::move(other.jobs_);
        error_ = other.error_;
    }
    return *this;
}

void ReadBatch::clear() noexcept { jobs_.clear(); storage_.rewind(); error_.clear(); }

void ReadBatch::reserve(std::size_t count) noexcept {
    if (error_) return;
    error_ = detail::as_error_code([&]() -> std::error_code { jobs_.reserve(count); return {}; });
}

void WriteBatch::add(WriteRequest request) noexcept {
    if (error_) return;
    error_ = detail::as_error_code([&]() -> std::error_code { requests_.push_back(request); return {}; });
}

WriteBatch::WriteBatch(const WriteBatch &other) noexcept { *this = other; }

WriteBatch &WriteBatch::operator=(const WriteBatch &other) noexcept {
    if (this == &other) return *this;
    const auto error = detail::as_error_code([&]() -> std::error_code {
        requests_ = other.requests_;
        return {};
    });
    error_ = other.error_ ? other.error_ : error;
    return *this;
}

void WriteBatch::overwrite(std::int64_t offset, MappedFileBytes bytes) noexcept {
    add({EditKind::overwrite, offset, bytes, 0});
}

void WriteBatch::insert(std::int64_t offset, MappedFileBytes bytes) noexcept {
    add({EditKind::insert, offset, bytes, 0});
}

void WriteBatch::erase(std::int64_t offset, std::size_t length) noexcept {
    add({EditKind::erase, offset, {}, length});
}

void WriteBatch::clear() noexcept { requests_.clear(); error_.clear(); }

void WriteBatch::reserve(std::size_t count) noexcept {
    if (error_) return;
    error_ = detail::as_error_code([&]() -> std::error_code { requests_.reserve(count); return {}; });
}

} // namespace mapped_file_io
