#include <mapped_file_io.hpp>

std::error_code submit(const mapped_file_io::ReadBatch &reads) {
    return mapped_file_io::run("input.bin", reads);
}
