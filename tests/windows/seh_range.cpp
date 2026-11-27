#define NOMINMAX
#include <windows.h>
#include <mapped_file_io.hpp>
#include <fstream>
#include <iostream>

namespace {
ULONG_PTR outside_address = 0;

LONG check_exception(EXCEPTION_POINTERS *info) noexcept {
    const auto &event = *info->ExceptionRecord;
    const bool expected = event.ExceptionCode == EXCEPTION_IN_PAGE_ERROR && event.NumberParameters == 3 &&
                          event.ExceptionInformation[1] == outside_address &&
                          event.ExceptionInformation[2] == ERROR_READ_FAULT;
    return expected ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

void submit(const mapped_file_io::ReadBatch &batch) {
    (void)mapped_file_io::run("range.bin", batch);
}

// Keep all C++ objects with destructors outside the native SEH frame.
bool reached_outer_handler(const mapped_file_io::ReadBatch &batch) {
    __try {
        submit(batch);
        return false;
    } __except (check_exception(GetExceptionInformation())) {
        return true;
    }
}
} // namespace

int main() {
    std::ofstream("range.bin", std::ios::binary) << "mapped view";
    mapped_file_io::ReadBatch batch;
    batch.add([](mapped_file_io::MappedFileBytes view) noexcept -> std::error_code {
        outside_address = reinterpret_cast<ULONG_PTR>(view.data() + view.size());
        ULONG_PTR args[]{0, outside_address, ERROR_READ_FAULT};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
        return {};
    });
    if (!reached_outer_handler(batch) || outside_address == 0) return 1;
    std::cout << "Out-of-range in-page exception reached the outer SEH handler\n";
}
