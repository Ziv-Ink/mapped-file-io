#include "mixed_model.hpp"
#include "pattern.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>

namespace fs = std::filesystem;
using namespace mapped_file_io;

// Keep the generated command list independent of WriteBatch::requests(). A bug
// in how the public builder stores commands must also disagree with the oracle.
static std::string read_bytes(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot reopen mixed-edit fixture");
    return {std::istreambuf_iterator<char>(input), {}};
}

int main(int argc, char **argv) {
    constexpr unsigned seed = 231123;
    std::minstd_rand rng(seed);
    const auto backup_dir = fs::absolute(argc > 2 ? argv[2] : ".");
    const char *path = "mixed-edits.bin";
    for (unsigned trial = 0; trial < 256; ++trial) {
        const auto size = rng() % 128;
        const auto original = fixture::pattern(size, 0, rng());
        const std::string initial(original.empty() ? "" : reinterpret_cast<const char *>(original.data()),
                                  original.size());
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(initial.data(), static_cast<std::streamsize>(initial.size()));
        output.close();
        if (!output) return 1;

        WriteBatch writes;
        std::array<fixture::Buffer, 16> storage;
        std::vector<WriteRequest> requests;
        for (std::size_t i = 0; i < storage.size(); ++i) {
            const auto kind = i == 0 ? 0U : static_cast<unsigned>(rng() % 3);
            const auto at = static_cast<std::size_t>(rng() % (original.size() + (kind == 0 ? 24U : 1U)));
            const auto offset = static_cast<std::int64_t>(at);
            const auto length = i == 0 ? 1U : static_cast<unsigned>(rng() % 16);
            auto &payload = storage[i];
            payload = fixture::pattern(length, 0, rng());
            if (kind == 0) {
                requests.push_back({EditKind::overwrite, offset, payload, 0});
                writes.overwrite(offset, payload);
            } else if (kind == 1) {
                requests.push_back({EditKind::insert, offset, payload, 0});
                writes.insert(offset, payload);
            } else {
                const auto count = std::min<std::size_t>(length, original.size() - at);
                requests.push_back({EditKind::erase, offset, {}, count});
                writes.erase(offset, count);
            }
        }
        const auto expected = fixture::mixed_model(initial, requests);
        const auto backup = backup_dir / ("mixed-before-" + std::to_string(trial));
        const auto backup_utf8 = backup.u8string();
        const std::string_view backup_name(reinterpret_cast<const char *>(backup_utf8.data()), backup_utf8.size());
        const bool with_backup = trial % 8 == 0;
        const auto error = with_backup ? run(path, writes, backup_name) : run(path, writes);
        if (error || read_bytes(path) != expected || (with_backup && read_bytes(backup) != initial)) {
            std::cerr << "mixed-edit oracle failed at seed " << seed << ", trial " << trial
                      << ", submission error " << error.message() << '\n';
            return 1;
        }
    }
    std::cout << "Verified 256 generated mixed batches, 4096 edits and 32 pre-edit snapshots\n";
}
