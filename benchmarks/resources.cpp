#include "fixture.hpp"

#include <atomic>
#include <cstdlib>
#include <limits>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <dirent.h>
#include <mach/mach.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

namespace counters {
struct Header { void *allocation; std::size_t size; };
std::atomic<std::size_t> blocks{}, bytes{}, allocations{};

void *allocate(std::size_t size, std::size_t alignment) {
    alignment = std::max(alignment, alignof(Header));
    if (size > std::numeric_limits<std::size_t>::max() - sizeof(Header) - alignment)
        throw std::bad_alloc();
    void *memory = std::malloc(sizeof(Header) + alignment + size);
    if (!memory) throw std::bad_alloc();
    const auto address = (reinterpret_cast<std::uintptr_t>(memory) + sizeof(Header) + alignment - 1)
                         & ~(alignment - 1);
    auto *header = reinterpret_cast<Header *>(address) - 1;
    ::new (header) Header{memory, size};
    blocks.fetch_add(1, std::memory_order_relaxed);
    bytes.fetch_add(size, std::memory_order_relaxed);
    allocations.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<void *>(address);
}
void release(void *p) noexcept {
    if (!p) return;
    auto *header = static_cast<Header *>(p) - 1;
    blocks.fetch_sub(1, std::memory_order_relaxed);
    bytes.fetch_sub(header->size, std::memory_order_relaxed);
    std::free(header->allocation);
}
} // namespace counters

#ifdef _MSC_VER
_Use_decl_annotations_
#endif
void *operator new(std::size_t n) { return counters::allocate(n, alignof(std::max_align_t)); }
#ifdef _MSC_VER
_Use_decl_annotations_
#endif
void *operator new[](std::size_t n) { return ::operator new(n); }
void *operator new(std::size_t n, std::align_val_t a) { return counters::allocate(n, static_cast<std::size_t>(a)); }
void *operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
void operator delete(void *p) noexcept { counters::release(p); }
void operator delete[](void *p) noexcept { counters::release(p); }
void operator delete(void *p, std::size_t) noexcept { counters::release(p); }
void operator delete[](void *p, std::size_t) noexcept { counters::release(p); }
void operator delete(void *p, std::align_val_t) noexcept { counters::release(p); }
void operator delete[](void *p, std::align_val_t) noexcept { counters::release(p); }
void operator delete(void *p, std::size_t, std::align_val_t) noexcept { counters::release(p); }
void operator delete[](void *p, std::size_t, std::align_val_t) noexcept { counters::release(p); }

namespace bench {
void snapshot(const char *phase) {
    const auto blocks = counters::blocks.load();
    const auto bytes = counters::bytes.load();
    const auto allocated = counters::allocations.load();
    std::int64_t rss = -1, handles = -1, regions = -1;
#ifdef _WIN32
    DWORD count = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &count)) handles = count;
    PROCESS_MEMORY_COUNTERS memory{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)))
        rss = static_cast<std::int64_t>(memory.WorkingSetSize);
    MEMORY_BASIC_INFORMATION info{};
    std::uintptr_t address = 0;
    regions = 0;
    while (VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof(info)) == sizeof(info)) {
        if (info.State != MEM_FREE) ++regions;
        if (info.RegionSize > std::numeric_limits<std::uintptr_t>::max() - address) break;
        address += info.RegionSize;
    }
#else
#ifdef __APPLE__
    const char *fds = "/dev/fd";
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
        rss = static_cast<std::int64_t>(info.resident_size);
    vm_address_t address = 0;
    vm_size_t length = 0;
    vm_region_basic_info_data_64_t region{};
    regions = 0;
    while (true) {
        count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        const auto status = vm_region_64(mach_task_self(), &address, &length, VM_REGION_BASIC_INFO_64,
                            reinterpret_cast<vm_region_info_t>(&region), &count, &object);
        if (status != KERN_SUCCESS) break;
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        ++regions;
        if (length > std::numeric_limits<vm_address_t>::max() - address) break;
        address += length;
    }
#else
    const char *fds = "/proc/self/fd";
    std::ifstream status("/proc/self/statm");
    std::int64_t total = 0, resident = 0;
    if (status >> total >> resident) rss = resident * ::sysconf(_SC_PAGESIZE);
    status.close();
    std::ifstream maps("/proc/self/maps");
    if (maps) {
        std::string line;
        regions = 0;
        while (std::getline(maps, line)) ++regions;
    }
    maps.close();
#endif
    if (DIR *dir = opendir(fds)) {
        handles = -1; // exclude the enumeration handle
        while (auto *entry = readdir(dir)) if (entry->d_name[0] != '.') ++handles;
        closedir(dir);
    }
#endif
    std::cout << phase << ',' << blocks << ',' << bytes << ',' << allocated << ','
              << regions << ',' << handles << ',' << rss << '\n';
}
} // namespace bench

int main(int argc, char **argv) {
    try {
        using namespace bench;
        check(argc == 2, "usage: mapped_file_io_resources FIXTURE_ROOT");
        auto dir = fixture_directory(argv[1], "mapped-file-io-resources");
        auto seed = pattern(256 * 1024);
        std::vector<std::string> files;
        for (int i = 0; i < 24; ++i) {
            auto path = dir / (std::to_string(i) + ".bin");
            write(path, seed);
            files.push_back(utf8(path));
        }
        std::cout << "phase,live_cpp_blocks,live_cpp_bytes,total_cpp_allocations,process_vm_regions,handles_or_fds,resident_bytes\n";
        snapshot("baseline");
        {
            ReadBatch batch;
            for (int cycle = 0; cycle < 3; ++cycle) {
                for (int i = 0; i < 8192; ++i)
                    batch.add([](MappedFileBytes) noexcept -> std::error_code { return {}; });
                check(batch.error());
                check(batch.requests().size() == 8192, "filled batch");
                snapshot("filled");
                batch.clear();
                check(batch.requests().empty(), "empty batch");
                snapshot("cleared");
            }
        }
        snapshot("destroyed");
        std::uint64_t touched = 0, expected = 0;
        for (std::size_t i = 0; i < seed.size(); i += 4096) expected += std::to_integer<unsigned>(seed[i]);
        ReadBatch touch;
        touch.add([&](MappedFileBytes b) noexcept -> std::error_code {
            touched = 0;
            for (std::size_t i = 0; i < b.size(); i += 4096) touched += std::to_integer<unsigned>(b[i]);
            return {};
        });
        for (std::size_t i = 0; i < files.size(); ++i) {
            check(run(files[i], touch));
            check(touched == expected, "touched page checksum");
            if (i == 0) snapshot("touched_one");
            if (i == 15) snapshot("touched_sixteen");
        }
        snapshot("touched_twenty_four");
        check(run(files.front(), touch));
        check(touched == expected, "reopened checksum");
        snapshot("reopened_first");
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n'; return 1;
    }
}
