#include "atomic_support.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#define CHECK(condition)                                                                                       \
    do {                                                                                                       \
        if (!(condition)) {                                                                                    \
            std::cerr << "Failed at line " << __LINE__ << std::endl;                                           \
            std::exit(1);                                                                                      \
        }                                                                                                      \
    } while (false)
static void put(const char *name, const char *data) { std::ofstream(name, std::ios::binary) << data; }
static std::string get(const char *name) {
    std::ifstream f(name, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
static void ok(std::error_code e, int line) {
    if (e) {
        std::cerr << line << ": " << e.value() << " " << e.message() << std::endl;
        std::exit(2);
    }
}
#define OK(x) ok((x), __LINE__)
int main(int argc, char **argv) {
    const auto directory = std::filesystem::absolute(argc > 2 ? argv[2] : ".");
    const auto backup = (directory / "backup").string();
    const auto existing = (directory / "existing").string();
    constexpr auto file = "source.bin";
    put(file, "abcd");
    auto byte = [](const char &c) { return std::as_bytes(std::span(&c, 1)); };
    const char x = 'X', y = 'Y', z = 'Z';
    ReadBatch r;
    auto read = [](MappedFileBytes b, size_t &n) noexcept -> std::error_code {
        n = b.size();
        return {};
    };
    std::array<size_t, 20> sizes{};
    for (auto &n : sizes)
        r.add(read, n);
    OK(run(file, r, ReadHint::compute_heavy));
    for (auto n : sizes)
        CHECK(n == 4);
    WriteFailure f;
    WriteBatch w;
    w.insert(1, byte(x));
    w.erase(2, 1);
    w.overwrite(3, byte(y));
    w.overwrite(7, byte(z));
    WriteBatch c = w;
    OK(run(file, c, {}, &f));
    CHECK(get(file) == std::string("aXbY\0\0\0Z", 8));
    OK(run(file, r));
    for (auto n : sizes)
        CHECK(n == 8);
    w.clear();
    w.erase(1, 7);
    OK(run(file, w));
    CHECK(get(file) == "a");
    const auto atomic_error = atomic_overwrite(file, byte(z), 2);
    const auto before_backup = fixture::expect_atomics ? std::string("a\0Z\0", 4) : std::string("a");
    if (fixture::expect_atomics) {
        OK(atomic_error);
    } else {
        CHECK(atomic_error == std::errc::operation_not_supported);
    }
    CHECK(get(file) == before_backup);
    CHECK(atomic_overwrite(file, std::as_bytes(std::span("xy", 2)), 7) == std::errc::invalid_argument);
    w.clear();
    w.overwrite(20, byte(y));
    put(existing.c_str(), "keep");
    auto e = run(file, w, existing, &f);
    CHECK(e && !f.original_may_have_changed && get(existing.c_str()) == "keep" && get(file) == before_backup);
    e = run(file, w, backup, &f);
    if (e) {
        std::cerr << "backup stage " << int(f.stage) << " backup " << int(f.backup) << " cleanup "
                  << f.cleanup_error.message() << "\n";
    }
    OK(e);
    CHECK(get(backup.c_str()) == before_backup && get(file).size() == 21);
    w.clear();
    w.erase(0, 21);
    OK(run(file, w));
    OK(run(file, r));
    for (auto n : sizes)
        CHECK(n == 0);
    put("source.backup.bin", "hold");
    w.clear();
    w.insert(0, byte(x));
    CHECK(run(file, w) == FileError::recovery_required);
    std::cout << "passed pathname parity cases\n";
}
