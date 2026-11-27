#include <atomic>
#include <unistd.h>
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
static int held_fd = -1, held_call = 0, flush_calls = 0;
static std::atomic<int> *flush_entered, *flush_finish;
extern "C" int mapped_io_probe_fsync(int fd) {
    if (fd == held_fd && ++flush_calls == held_call) {
        flush_entered->store(1);
        while (!flush_finish->load()) {
        }
    }
    return ::fsync(fd);
}
#define EXPORT extern "C" __attribute__((visibility("default")))
EXPORT int probe_read(int fd, std::atomic<int> *entered_flag, std::atomic<int> *finish_flag) {
    ReadBatch batch;
    batch.add(
        [](MappedFileBytes bytes, std::atomic<int> *entered,
           std::atomic<int> *finish) noexcept -> std::error_code {
            if (bytes.empty())
                return FileError::unexpected_eof;
            volatile auto v = bytes.front();
            (void)v;
            if (entered)
                entered->store(1);
            if (finish)
                while (!finish->load()) {
                }
            return {};
        },
        entered_flag, finish_flag);
    return run(fd, batch).value();
}
EXPORT int probe_write(int fd, int backup, std::atomic<int> *entered, std::atomic<int> *finish) {
    held_fd = entered ? fd : -1;
    held_call = backup >= 0 ? 2 : 1;
    flush_calls = 0;
    flush_entered = entered;
    flush_finish = finish;
    const std::byte value{42};
    WriteBatch batch;
    batch.overwrite(0, {&value, 1});
    return (backup < 0 ? run(fd, batch) : run(fd, batch, backup)).value();
}

using NestedOperation = int (*)(int, const char *, int);
EXPORT int probe_operation(int fd, const char *path, int operation) {
    ReadBatch reads;
    reads.add([](MappedFileBytes) noexcept -> std::error_code { return {}; });
    std::byte value{99};
    WriteBatch writes;
    writes.overwrite(0, {&value, 1});
    switch (operation) {
    case 0:
        return run(fd, reads).value();
    case 1:
        return run(std::string_view(path), reads).value();
    case 2:
        return run(fd, writes).value();
    case 3:
        return run(std::string_view(path), writes).value();
    case 4:
        return atomic_overwrite(fd, {&value, 1}, 0).value();
    default:
        return atomic_overwrite(std::string_view(path), {&value, 1}, 0).value();
    }
}
EXPORT int probe_nested(int source_fd, const char *source_path, int operation_id, NestedOperation callback) {
    ReadBatch reads;
    reads.add([](MappedFileBytes, int fd, const char *path, int operation, NestedOperation nested) noexcept
                  -> std::error_code { return {nested(fd, path, operation), std::generic_category()}; },
              source_fd, source_path, operation_id, callback);
    return run(source_fd, reads).value();
}
