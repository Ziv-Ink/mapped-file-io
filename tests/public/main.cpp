#include <fstream>
#include <mapped_file_io.hpp>

mapped_file_io::ReadBatch create_batch(std::byte &);
std::error_code submit(const mapped_file_io::ReadBatch &);

int main() {
    std::byte first{};
    auto batch = create_batch(first);
    std::ofstream("input.bin", std::ios::binary).put('X');
    if (submit(batch) || first != std::byte{'X'})
        return 1;
    std::ofstream("input.bin", std::ios::trunc).close();
    const auto error = submit(batch);
    return error == mapped_file_io::FileError::unexpected_eof &&
                   std::string_view(error.category().name()) == "mapped_file_io"
               ? 0
               : 2;
}
