#include <vector>
#include <mapped_file_io.hpp>
#include <mapped_file_io.hpp>

mapped_file_io::ReadBatch create_batch(std::byte &first) {
    mapped_file_io::ReadBatch batch;
    batch.add(
        [](std::span<const std::byte> bytes, std::byte &out) noexcept -> std::error_code {
            if (bytes.empty())
                return mapped_file_io::FileError::unexpected_eof;
            out = bytes.front();
            return {};
        },
        first);
    return batch;
}
