#include <atomic>
#include <mapped_file_io.hpp>
#include <thread>

using namespace mapped_file_io;
using Check = int (*)(int);
#define EXPORT extern "C" __attribute__((visibility("default")))

EXPORT int mapped_io_read(int fd, std::atomic<bool> *entered, std::atomic<bool> *release, Check nested) {
    ReadBatch batch;
    batch.add([=](MappedFileBytes view) noexcept -> std::error_code {
        if (view.empty())
            return FileError::unexpected_eof;
        if (entered)
            entered->store(true);
        if (nested && nested(fd) != EINPROGRESS)
            return std::make_error_code(std::errc::invalid_argument);
        if (release)
            while (!release->load())
                std::this_thread::yield();
        return {};
    });
    return run(fd, batch).value();
}

EXPORT int mapped_io_write(int fd) {
    std::byte marker{42};
    WriteBatch batch;
    batch.overwrite(0, {&marker, 1});
    return run(fd, batch).value();
}
