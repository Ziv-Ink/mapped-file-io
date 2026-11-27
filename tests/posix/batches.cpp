#include <mapped_file_io.hpp>
using namespace mapped_file_io;
#include "fixture.hpp"
#include <random>
#include <iostream>
using fixture::Buffer;
using fixture::require;
namespace fs = std::filesystem;
Buffer reopen(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), {});
    Buffer b(s.size());
    std::memcpy(b.data(), s.data(), s.size());
    return b;
}
std::error_code first(MappedFileBytes b, std::byte &out) noexcept {
    if (b.empty())
        return FileError::unexpected_eof;
    out = b[0];
    return {};
}
template <class F, class... A>
concept CanAdd = requires(ReadBatch b, F fn, A &&...a) { b.add(fn, std::forward<A>(a)...); };
static_assert(CanAdd<decltype(&first), std::byte &>);
static_assert(!CanAdd<decltype(&first), std::byte>);
static_assert(!CanAdd<void (*)(MappedFileBytes) noexcept>);
static_assert(!CanAdd<std::error_code (*)(MappedFileBytes)>);
void basic(const fs::path &dir, const fs::path &backup_dir) {
    const auto path = (dir / "original").string(), other = (dir / "other").string();
    auto original = fixture::pattern(8192);
    fixture::write_file(path, original);
    fixture::write_file(other, Buffer(64, std::byte{233}));
    int fd = ::open(path.c_str(), O_RDWR);
    require(fd >= 0, "open fd");
    require(::lseek(fd, 13, SEEK_SET) == 13, "set cursor");
    std::byte out{};
    ReadBatch reads;
    reads.add(first, out);
    require(!run(path, reads) && out == original.front(), "path read");
    require(!run(fd, reads) && out == original.front(), "fd read");
    require(!run(other, reads) && out == std::byte{233}, "batch reusable on other file");
    require(reads.requests().size() == 1, "batch not consumed");
    ReadBatch bad;
    bad.add(first, out);
    bad.add(static_cast<decltype(&first)>(nullptr), out);
    out = std::byte{199};
    require(run(path, bad) == std::errc::invalid_argument && out == std::byte{199},
            "null callback rejected before any callback");
    require(run(path, reads, static_cast<ReadHint>(99)) == std::errc::invalid_argument, "invalid hint");
    require(run(-1, reads) == std::errc::bad_file_descriptor, "invalid fd");
    const int wo = ::open(path.c_str(), O_WRONLY), ro = ::open(path.c_str(), O_RDONLY),
              append = ::open(path.c_str(), O_RDWR | O_APPEND);
    require(run(wo, reads) == std::errc::bad_file_descriptor, "write-only read rejected");
    const Buffer patch{std::byte{251}, std::byte{252}};
    WriteBatch edits;
    edits.overwrite(2, patch);
    WriteFailure failure;
    require(run(ro, edits, {}, &failure) == std::errc::bad_file_descriptor &&
                !failure.original_may_have_changed,
            "readonly write rejected");
    require(run(wo, edits) == std::errc::bad_file_descriptor, "mapped writer requires read-write descriptor");
    require(run(append, edits) == std::errc::invalid_argument, "append descriptor rejected");
    const auto backup = (backup_dir / "batch-before").string();
    require(!run(fd, edits, backup, &failure) && reopen(backup) == original, "fd write durable backup");
    auto expected = original;
    expected[2] = patch[0];
    expected[3] = patch[1];
    require(reopen(path) == expected, "fd write reopened bytes");
    require(edits.requests().size() == 1, "write batch retained");
    require(run(fd, edits, backup, &failure) == std::errc::file_exists && !failure.original_may_have_changed &&
                reopen(path) == expected,
            "backup failure preserves original");
    const auto marker = fs::path(path).parent_path() / "original.backup";
    fixture::write_file(marker, Buffer{});
    require(run(path, edits) == FileError::recovery_required, "path recovery marker retained");
    require(!run(fd, edits), "fd authority ignores sibling marker");
    fs::remove(marker);
    WriteBatch invalid;
    invalid.overwrite(-1, patch);
    require(run(fd, invalid, {}, &failure) == std::errc::invalid_argument &&
                !failure.original_may_have_changed && reopen(path) == expected,
            "preflight preserves original");
    require(::lseek(fd, 0, SEEK_CUR) == 13, "fd cursor unchanged");
    // Supplying an fd follows its inode. A path is selected only at submission.
    const auto moved = path + ".moved";
    fs::rename(path, moved);
    fixture::write_file(path, Buffer(64, std::byte{99}));
    require(!run(path, reads) && out == std::byte{99}, "path selects new inode at submission");
    require(!run(fd, reads) && out == expected.front(), "fd follows renamed original");
    require(!run(fd, edits) && reopen(path) == Buffer(64, std::byte{99}),
            "fd write targets renamed inode only");
    fs::remove(moved);
    struct stat unlinked_status{};
    const auto status = ::fstat(fd, &unlinked_status);
    const auto status_errno = errno;
    const auto unlinked_error = run(fd, reads);
    if (status == 0)
        require(!unlinked_error && out == expected.front(), "unlinked descriptor remains readable");
    else {
        require(unlinked_error == std::error_code(status_errno, std::generic_category()),
                "metadata failure returned safely");
        std::cout << "Filesystem limitation: unlinked fd fstat failed with " << status_errno
                  << "; mapped read rejected safely\n";
    }
    auto unlinked_write = run(fd, edits);
    require((status == 0 ? !unlinked_write : bool(unlinked_write)) && reopen(path) == Buffer(64, std::byte{99}),
            "fd write follows open unlinked inode when filesystem permits metadata");
    require(::fcntl(fd, F_GETFD) >= 0, "caller descriptor remains open");
    ::close(fd);
    ::close(ro);
    ::close(wo);
    ::close(append);
    int pipefd[2];
    require(::pipe(pipefd) == 0, "pipe");
    require(run(pipefd[0], reads) == FileError::not_regular_file, "nonregular rejected");
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    reads.clear();
    edits.clear();
    require(reads.requests().empty() && edits.requests().empty(), "clear batches");
}
void replacement_during_read(const fs::path &dir) {
    const auto p = (dir / "replace").string(), q = (dir / "new").string();
    fixture::write_file(p, Buffer(64, std::byte{1}));
    fixture::write_file(q, Buffer(64, std::byte{2}));
    ReadBatch b;
    b.add([&](MappedFileBytes) noexcept -> std::error_code {
        return ::rename(q.c_str(), p.c_str()) ? std::error_code(errno, std::generic_category())
                                              : std::error_code{};
    });
    require(run(p, b) == FileError::file_changed, "replacement during callback rejected");
}
void nested_and_mask(const fs::path &dir) {
    auto p = (dir / "mask").string();
    fixture::write_file(p, Buffer(64, std::byte{1}));
    std::byte out{};
    ReadBatch child, parent;
    child.add(first, out);
    auto nested = std::error_code{};
    parent.add([&](MappedFileBytes) noexcept -> std::error_code {
        nested = run(p, child);
        return {};
    });
    require(!run(p, parent) && nested == std::errc::operation_in_progress, "nested admission rejects");
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGBUS);
    require(!pthread_sigmask(SIG_BLOCK, &mask, &old), "block SIGBUS");
    require(run(p, child) == std::errc::operation_not_permitted, "blocked signal rejected");
    require(!pthread_sigmask(SIG_SETMASK, &old, nullptr), "restore mask");
}
void descriptors_and_pool(const fs::path &dir) {
    auto p = (dir / "fd-reuse").string(), q = (dir / "fd-other").string();
    fixture::write_file(p, Buffer(64, std::byte{1}));
    fixture::write_file(q, Buffer(64, std::byte{2}));
    int a = ::open(p.c_str(), O_RDONLY), b = ::open(q.c_str(), O_RDONLY);
    require(a >= 0 && b >= 0, "fd reuse open");
    ReadBatch reads;
    std::byte out{};
    reads.add(first, out);
    require(!run(a, reads) && out == std::byte{1}, "initial fd");
    require(::dup2(b, a) == a && !run(a, reads) && out == std::byte{2}, "fd number reuse revalidates identity");
    ::close(a);
    ::close(b);
    constexpr unsigned capacity = 16;
    std::atomic<unsigned> entered{};
    std::atomic<bool> release{};
    std::vector<std::thread> holders;
    for (unsigned i = 0; i < capacity; ++i) {
        auto name = (dir / ("p" + std::to_string(i))).string();
        fixture::write_file(name, Buffer(1));
        holders.emplace_back([&, name] {
            ReadBatch held;
            held.add([&](MappedFileBytes) noexcept -> std::error_code {
                ++entered;
                while (!release.load())
                    std::this_thread::yield();
                return {};
            });
            require(!run(name, held), "hold mapped file");
        });
    }
    while (entered != capacity)
        std::this_thread::yield();
    require(run(p, reads) == std::errc::no_buffer_space, "active entries not evicted");
    release = true;
    for (auto &thread : holders)
        thread.join();
    require(!run(p, reads), "idle entries evicted");
}
void concurrent(const fs::path &dir) {
    const auto p = (dir / "concurrent").string();
    fixture::write_file(p, Buffer(4096, std::byte{11}));
    const int fd = ::open(p.c_str(), O_RDWR);
    require(fd >= 0, "concurrent fd");
    std::atomic_bool entered = false, release = false, write_done = false;
    ReadBatch hold;
    hold.add([&](MappedFileBytes b) noexcept -> std::error_code {
        entered = true;
        while (!release.load()) {
        }
        return b.front() == std::byte{11} ? std::error_code{} : FileError::file_changed;
    });
    std::error_code re, we;
    std::thread reader([&] { re = run(fd, hold); });
    while (!entered.load())
        std::this_thread::yield();
    Buffer patch{std::byte{22}};
    WriteBatch edits;
    edits.overwrite(0, patch);
    std::thread writer([&] {
        we = run(p, edits);
        write_done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    require(!write_done, "path write waits for borrowed reader");
    release = true;
    reader.join();
    writer.join();
    require(!re && !we, "cooperative lock completes");
    // Same descriptor shared by callers: both batches must retain their lock until completion.
    std::atomic_bool start = false;
    std::array<std::thread, 4> workers;
    for (auto &worker : workers)
        worker = std::thread([&] {
            while (!start) {
            }
            for (unsigned i = 0; i < 60; ++i) {
                std::byte out{};
                ReadBatch b;
                b.add(first, out);
                require(!run(fd, b) && out == std::byte{22}, "concurrent borrowed read");
            }
        });
    start = true;
    for (auto &worker : workers)
        worker.join();
    ::close(fd);
}
void fd_edits(const fs::path &dir) {
    const auto p = (dir / "mixed").string();
    std::minstd_rand rng(91);
    for (unsigned trial = 0; trial < 128; ++trial) {
        auto before = fixture::pattern(1024, 0, trial);
        fixture::write_file(p, before);
        int fd = ::open(p.c_str(), O_RDWR);
        require(fd >= 0, "mixed open");
        auto a = fixture::pattern(13, 0, rng()), b = fixture::pattern(31, 0, rng());
        WriteBatch batch;
        batch.insert(10, a);
        batch.overwrite(200, b);
        batch.erase(700, 17);
        Buffer expected = before;
        expected.erase(expected.begin() + 700, expected.begin() + 717);
        std::copy(b.begin(), b.end(), expected.begin() + 200);
        expected.insert(expected.begin() + 10, a.begin(), a.end());
        require(!run(fd, batch) && reopen(p) == expected, "fd mixed model");
        ::close(fd);
    }
}
int main(int argc, char **argv) {
    fixture::TempDirectory t(argc > 1 ? argv[1] : ".");
    fixture::TempDirectory backups(argc > 2 ? argv[2] : t.path);
    basic(t.path, backups.path);
    replacement_during_read(t.path);
    nested_and_mask(t.path);
    descriptors_and_pool(t.path);
    concurrent(t.path);
    fd_edits(t.path);
    std::cout << "PASS batch API, descriptor ownership, modes, identity, locks, backups, reuse, 128 fd mixed "
                 "models\n";
}
