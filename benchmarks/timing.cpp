#include "fixture.hpp"

#include <charconv>
#include <limits>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace bench {
using Clock = std::chrono::steady_clock;
constexpr std::size_t MiB = 1024 * 1024;

struct Samples {
    int measured, warmups;

    template<class Setup, class Work, class Verify>
    void measure(const char *name, std::size_t operations, Setup setup, Work work, Verify verify) const {
        for (int sample = -warmups; sample < measured; ++sample) {
            setup();
            const auto begin = Clock::now();
            work();
            const auto end = Clock::now();
            const auto observed = verify();
            if (sample >= 0)
                std::cout << name << ',' << sample << ',' << operations << ','
                          << std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()
                          << ',' << observed << '\n';
        }
    }
};
constexpr auto nothing = [] {};

std::error_code tail(MappedFileBytes bytes, std::uint64_t &result, std::size_t index) noexcept {
    if (index >= bytes.size()) return FileError::unexpected_eof;
    result = std::to_integer<unsigned>(bytes[bytes.size() - 1 - index]);
    return {};
}

void fill(ReadBatch &batch, std::span<std::uint64_t> outputs) {
    for (std::size_t i = 0; i < outputs.size(); ++i) batch.add(tail, outputs[i], i);
    check(batch.error());
}

void read_cases(Samples samples, const fs::path &dir, const Bytes &seed) {
    auto file = dir / "read.bin";
    write(file, seed);
    auto path = utf8(file);
    std::uint64_t result = 0;
    ReadBatch tail_batch;
    tail_batch.add(tail, result, std::size_t{0});
    auto verify_tail = [&] {
        check(result == std::to_integer<unsigned>(seed.back()), "tail checksum");
        return result;
    };

    // The first submitted nonempty batch in this process.
    Samples{1, 0}.measure("read_first", 1, nothing, [&] { check(run(path, tail_batch)); }, verify_tail);
    ReadBatch empty;
    samples.measure("read_empty", 128, nothing, [&] {
        for (int i = 0; i < 128; ++i) check(run(path, empty));
    }, [&] { return empty.requests().size(); });
    ReadBatch minimal;
    std::size_t calls = 0;
    minimal.add([&](MappedFileBytes) noexcept -> std::error_code { ++calls; return {}; });
    samples.measure("read_minimal", 32, [&] { calls = 0; }, [&] {
        for (int i = 0; i < 32; ++i) check(run(path, minimal));
    }, [&] { check(calls == 32, "callback count"); return calls; });
    samples.measure("read_pooled_tail", 32, nothing, [&] {
        for (int i = 0; i < 32; ++i) check(run(path, tail_batch));
    }, verify_tail);
#ifndef _WIN32
    const int fd = ::open(file.c_str(), O_RDONLY);
    check(fd >= 0, "open borrowed fd");
    samples.measure("read_fd_tail", 32, nothing, [&] {
        for (int i = 0; i < 32; ++i) check(run(fd, tail_batch));
    }, verify_tail);
    check(::close(fd) == 0, "close borrowed fd");
#endif
    Bytes copied(4 * MiB);
    ReadBatch copy_batch;
    copy_batch.add([&](MappedFileBytes b) noexcept -> std::error_code {
        if (b.size() < copied.size()) return FileError::unexpected_eof;
        std::memcpy(copied.data(), b.data(), copied.size());
        return {};
    });
    samples.measure("read_copy_4m", 1, nothing, [&] { check(run(path, copy_batch)); }, [&] {
        check(std::equal(copied.begin(), copied.end(), seed.begin()), "full copy");
        return checksum(copied);
    });
    ReadBatch pages;
    auto touch = [](MappedFileBytes bytes) {
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < bytes.size(); i += 4096) sum += std::to_integer<unsigned>(bytes[i]);
        return sum;
    };
    pages.add([&](MappedFileBytes b) noexcept -> std::error_code { result = touch(b); return {}; });
    samples.measure("read_touch_4k", 1, nothing, [&] { check(run(path, pages)); }, [&] {
        check(result == touch(seed), "page samples"); return result;
    });

    std::vector<std::string> paths;
    Bytes churn_fixture(seed.begin(), seed.begin() + 4096);
    for (int i = 0; i < 24; ++i) {
        auto next = dir / ("churn-" + std::to_string(i) + ".bin");
        churn_fixture.back() = std::byte(i + 1);
        write(next, churn_fixture);
        paths.push_back(utf8(next));
    }
    std::uint64_t churn_sum = 0;
    ReadBatch churn;
    churn.add([&](MappedFileBytes bytes) noexcept -> std::error_code {
        if (bytes.empty()) return FileError::unexpected_eof;
        churn_sum += std::to_integer<unsigned>(bytes.back());
        return {};
    });
    samples.measure("read_churn_24", paths.size(), [&] { churn_sum = 0; }, [&] {
        for (const auto &p : paths) check(run(p, churn));
    }, [&] {
        check(churn_sum == 300, "churn tail sum"); return churn_sum;
    });

    for (std::size_t count : {1U, 16U, 128U}) {
        std::vector<std::uint64_t> out(count);
        ReadBatch batch;
        fill(batch, out);
        const auto label = "read_batch_" + std::to_string(count);
        samples.measure(label.c_str(), 1, nothing, [&] { check(run(path, batch)); }, [&] {
            for (std::size_t i = 0; i < count; ++i)
                check(out[i] == std::to_integer<unsigned>(seed[seed.size() - 1 - i]), "batch tail");
            return std::accumulate(out.begin(), out.end(), UINT64_C(0));
        });
    }
    std::array<std::uint64_t, 4> sums{};
    ReadBatch heavy;
    for (std::size_t i = 0; i < sums.size(); ++i)
        heavy.add([&, i](MappedFileBytes b) noexcept -> std::error_code {
            sums[i] = checksum(b.subspan(i * MiB, MiB)); return {};
        });
    auto verify_sums = [&] {
        for (std::size_t i = 0; i < sums.size(); ++i)
            check(sums[i] == checksum(std::span(seed).subspan(i * MiB, MiB)), "compute checksum");
        return std::accumulate(sums.begin(), sums.end(), UINT64_C(0));
    };
    samples.measure("compute_default_4", 1, nothing, [&] { check(run(path, heavy)); }, verify_sums);
    samples.measure("compute_hint_4", 1, nothing, [&] { check(run(path, heavy, ReadHint::compute_heavy)); }, verify_sums);
}

struct alignas(128) AlignedCallback {
    std::array<std::uint64_t, 16> capture{};
    std::error_code operator()(MappedFileBytes, std::uint64_t &out) const noexcept {
        out = capture[0]; return {};
    }
};

void construction_cases(Samples samples, const fs::path &dir) {
    auto path = utf8(dir / "read.bin");
    constexpr std::size_t count = 128;
    std::array<std::uint64_t, count> out{};
    std::vector<ReadBatch> batches;
    batches.reserve(count);
    samples.measure("batch_construct", count, [&] { batches.clear(); }, [&] {
        for (std::size_t i = 0; i < count; ++i) batches.emplace_back();
    }, [&] {
        check(batches.size() == count, "batch count");
        for (auto &b : batches) check(b.requests().empty() && !b.error(), "empty constructed batch");
        return batches.size();
    });
    samples.measure("batch_reserve_128", count, [&] { for (auto &b : batches) b = ReadBatch{}; }, [&] {
        for (auto &b : batches) b.reserve(count);
    }, [&] {
        for (auto &b : batches) check(b.error());
        return batches.size();
    });

    for (const bool aligned : {false, true}) {
        ReadBatch b;
        auto add = [&] {
            if (!aligned) { fill(b, out); return; }
            for (std::size_t i = 0; i < count; ++i) {
                AlignedCallback callback;
                callback.capture[0] = i;
                b.add(callback, out[i]);
            }
            check(b.error());
        };
        auto verify = [&] {
            check(b.requests().size() == count, "job count");
            check(run(path, b));
            for (std::size_t i = 0; i < count; ++i) {
                const auto index = 8 * MiB - 1 - i;
                const auto expected = aligned ? i : ((index * 17 + index / 251 + 3) & 0xff);
                check(out[i] == expected, "constructed callback result");
            }
            return std::accumulate(out.begin(), out.end(), UINT64_C(0));
        };
        samples.measure(aligned ? "batch_add_aligned_128" : "batch_add_128", count,
                        [&] { b = ReadBatch{}; }, add, verify);
        samples.measure(aligned ? "batch_refill_aligned_128" : "batch_refill_128", count,
                        nothing, [&] { b.clear(); add(); }, verify);
        samples.measure(aligned ? "batch_clear_aligned_128" : "batch_clear_128", count,
                        [&] { b.clear(); add(); }, [&] { b.clear(); }, [&] {
                            check(b.requests().empty() && !b.error(), "batch clear");
                            return b.requests().size();
                        });
    }
}

enum class Edit { overwrite, large, many, grow, insert, erase, mixed, backup, atomic };

void edit_case(Samples samples, const fs::path &dir, const Bytes &seed, Edit kind, const char *name) {
    const std::size_t size = kind == Edit::large ? seed.size() : MiB;
    const auto initial = std::span(seed).first(size);
    Bytes expected(initial.begin(), initial.end());
    const Bytes payload(kind == Edit::large ? size : 8, std::byte{0x72});
    WriteBatch batch;
    switch (kind) {
    case Edit::large:
    case Edit::backup:
    case Edit::atomic:
    case Edit::overwrite:
        batch.overwrite(0, payload);
        std::copy(payload.begin(), payload.end(), expected.begin());
        break;
    case Edit::many:
        for (std::size_t i = 0; i < 8192; ++i) {
            batch.overwrite(static_cast<std::int64_t>(i * 16), payload);
            std::copy(payload.begin(), payload.end(), expected.begin() + i * 16);
        }
        break;
    case Edit::grow:
        batch.overwrite(static_cast<std::int64_t>(size + 8), payload);
        expected.resize(size + 8);
        expected.insert(expected.end(), payload.begin(), payload.end());
        break;
    case Edit::insert:
        batch.insert(32, payload);
        expected.insert(expected.begin() + 32, payload.begin(), payload.end());
        break;
    case Edit::erase:
        batch.erase(32, 8);
        expected.erase(expected.begin() + 32, expected.begin() + 40);
        break;
    case Edit::mixed:
        // The API addresses original coordinates. Apply the oracle backwards.
        batch.insert(32, payload);
        batch.erase(64, 3);
        batch.overwrite(128, payload);
        std::copy(payload.begin(), payload.end(), expected.begin() + 128);
        expected.erase(expected.begin() + 64, expected.begin() + 67);
        expected.insert(expected.begin() + 32, payload.begin(), payload.end());
        break;
    }
    check(batch.error());
    const auto file = dir / "edit.bin";
    const auto path = utf8(file);
    fs::path backup;
    std::string backup_utf8;
    int iteration = 0;
    auto setup = [&] {
        write(file, initial);
        if (kind == Edit::backup) {
            backup = dir / ("verified-backup-" + std::to_string(iteration++) + ".bin");
            check(!fs::exists(backup), "backup destination must be new");
            backup_utf8 = utf8(backup);
        }
    };
    auto perform = [&] {
        if (kind == Edit::atomic) return atomic_overwrite(path, payload, 0);
        if (kind == Edit::backup) return run(path, batch, backup_utf8);
        return run(path, batch);
    };
    // A filesystem or build can lack these capabilities. Validate untouched
    // bytes on rejection and emit an explicit capability record in the CSV.
    if (kind == Edit::backup || kind == Edit::atomic) {
        setup();
        const auto error = perform();
        if (error == std::errc::operation_not_supported ||
            (kind == Edit::backup && (error == std::errc::permission_denied ||
                                      error == std::errc::operation_not_permitted))) {
            check(std::ranges::equal(read(file), initial), "unsupported operation changed original");
            check(kind != Edit::backup || !fs::exists(backup), "unexpected backup publication");
            std::cout << name << ",-1,0,0,0\n";
            std::cerr << name << " unavailable: " << error.message() << '\n';
            return;
        }
        check(error);
        check(read(file) == expected, "probe final bytes");
        if (kind == Edit::backup) {
            check(std::ranges::equal(read(backup), initial), "probe backup bytes");
            check(fs::remove(backup), "remove verified probe backup");
        }
    }
    samples.measure(name, 1, setup, [&] { check(perform()); }, [&] {
        const auto actual = read(file);
        check(actual == expected, "edit result bytes");
        if (kind == Edit::backup) {
            check(std::ranges::equal(read(backup), initial), "backup bytes");
            check(fs::remove(backup), "remove verified backup");
        }
        return checksum(actual);
    });
}

int count_arg(const char *text, int minimum) {
    const auto end = text + std::strlen(text);
    int count = 0;
    const auto parsed = std::from_chars(text, end, count);
    check(parsed.ec == std::errc{} && parsed.ptr == end && count >= minimum && count <= 10000,
          "invalid sample count (maximum 10000)");
    return count;
}
} // namespace bench

int main(int argc, char **argv) {
    try {
        using namespace bench;
        check(argc >= 2 && argc <= 4, "usage: mapped_file_io_bench FIXTURE_ROOT [SAMPLES] [WARMUPS]");
        const Samples samples{argc > 2 ? count_arg(argv[2], 1) : 5,
                              argc > 3 ? count_arg(argv[3], 0) : 2};
        auto dir = fixture_directory(argv[1], "mapped-file-io-timing");
        const auto seed = pattern(8 * MiB);
        std::cout << "workload,sample,operations,elapsed_ns,checksum\n";
        read_cases(samples, dir, seed);
        construction_cases(samples, dir);
        for (const auto &[kind, name] : {std::pair{Edit::overwrite, "overwrite_8"},
                {Edit::large, "overwrite_8m"}, {Edit::many, "overwrite_8192"}, {Edit::grow, "grow"},
                {Edit::insert, "insert"}, {Edit::erase, "erase"}, {Edit::mixed, "mixed"},
                {Edit::backup, "backup_overwrite_8"}, {Edit::atomic, "atomic_8"}})
            edit_case(samples, dir, seed, kind, name);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
