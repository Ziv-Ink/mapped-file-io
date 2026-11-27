#include "fixture.hpp"
#ifdef __linux__
#include <sys/syscall.h>
#endif

namespace fs = std::filesystem;
using namespace mapped_file_io;
namespace {
fs::path destination;
bool race, force_link;
unsigned gate_calls, rename_decisions;
std::string read_bytes(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
} // namespace

// Probe the actual filesystem and security context. Some providers permit
// no-overwrite rename but deny hard links, even in an owner-only directory.
static std::error_code probe_link(const fs::path &dir, bool competing) {
    const auto source = dir / "link-source";
    const auto target = dir / "link-target";
    std::ofstream(source) << "source";
    if (competing)
        std::ofstream(target) << "other";
    std::error_code result;
    if (::linkat(AT_FDCWD, source.c_str(), AT_FDCWD, target.c_str(), 0) < 0)
        result = {errno, std::generic_category()};
    fs::remove(target);
    fs::remove(source);
    return result;
}

namespace mapped_file_io::testing {
void backup_publication_gate() {
    ++gate_calls;
    if (race) {
        std::ofstream competitor(destination, std::ios::binary);
        competitor << "other";
        competitor.close();
        fixture::require(competitor.good(), "competing publication");
    }
}
bool skip_backup_rename() noexcept {
    ++rename_decisions;
    return force_link;
}
} // namespace mapped_file_io::testing

int main(int argc, char **argv) {
    fixture::TempDirectory originals(argc > 1 ? argv[1] : ".");
    fixture::TempDirectory backups(argc > 2 ? argv[2] : ".");
    const auto original = originals.path / "data.bin";
    destination = backups.path / "before.bin";
    for (bool fallback : {false, true}) {
        for (bool competing : {false, true}) {
            force_link = fallback;
            race = competing;
            gate_calls = 0;
            std::ofstream(original, std::ios::binary) << "start";
            std::byte change{'X'};
            WriteBatch writes;
            writes.overwrite(0, {&change, 1});
            const auto expected = fallback    ? probe_link(backups.path, competing)
                                  : competing ? std::make_error_code(std::errc::file_exists)
                                              : std::error_code{};
            WriteFailure failure;
            auto error = run(original.string(), writes, destination.string(), &failure);
            fixture::require(gate_calls == 1, "reached publication after copy");
            fixture::require(error == expected, "publication agrees with no-overwrite filesystem primitive");
            if (error) {
                fixture::require(!failure.original_may_have_changed && read_bytes(original) == "start",
                                 "publication rejection preserves original");
                fixture::require(competing ? read_bytes(destination) == "other" : !fs::exists(destination),
                                 "rejection preserves competing destination or absence");
            } else {
                fixture::require(read_bytes(destination) == "start" && read_bytes(original) == "Xtart",
                                 "durable named publication");
            }
            fs::remove(destination);
            fixture::require(fs::is_empty(backups.path), "temporary staging name removed");
        }
    }
#if defined(__linux__) && defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
    fixture::require(rename_decisions > 0, "exercised rename fallback");
#endif
}
