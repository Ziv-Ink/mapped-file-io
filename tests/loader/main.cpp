#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <string_view>
#include <thread>
#include <unistd.h>

using Check = int (*)(int);
extern "C" int mapped_io_read(int, std::atomic<bool> *, std::atomic<bool> *, Check);
extern "C" int mapped_io_write(int);
using Read = decltype(&mapped_io_read);
using namespace std::chrono_literals;

static void check(bool ok, const char *message) {
    if (!ok) {
        std::perror(message);
        std::exit(1);
    }
}
static void *load(const char *path) {
    auto handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::fprintf(stderr, "%s\n", dlerror());
        std::exit(1);
    }
    return handle;
}
static bool can_lock(int fd) {
    struct flock range{};
    range.l_type = F_WRLCK;
    range.l_whence = SEEK_SET;
    if (fcntl(fd, F_OFD_SETLK, &range) < 0) {
        check(errno == EAGAIN || errno == EACCES, "competing lock");
        return false;
    }
    range.l_type = F_UNLCK;
    check(fcntl(fd, F_OFD_SETLK, &range) == 0, "unlock");
    return true;
}
int main(int argc, char **argv) {
    check(argc == 5, "mode and three plugins");
    const std::string_view mode = argv[1];
    const int fd = open("original", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(fd >= 0 && write(fd, "X", 1) == 1, "create fixture");
    if (mode.starts_with("invalid_")) {
        auto bad = load(argv[4]);
        auto record = static_cast<std::uint32_t *>(dlsym(bad, "mapped_file_io_dispatcher_v1"));
        check(record != nullptr, "test record");
        if (mode == "invalid_size")
            record[0] = 2;
        char owner[100];
        std::snprintf(owner, sizeof(owner), "%ld:%zx", static_cast<long>(getpid()),
                      reinterpret_cast<std::size_t>(record));
        check(setenv("MAPPED_FILE_IO_DISPATCHER_V1", owner, 1) == 0, "register incompatible layout");
        char value{};
        check(mapped_io_write(fd) == ENOTSUP && pread(fd, &value, 1, 0) == 1 && value == 'X',
              "reject before mutation");
        return 0;
    }
    auto a = load(argv[2]), b = load(argv[3]);
    auto reader = reinterpret_cast<Read>(dlsym(a, "mapped_io_read"));
    auto peer_read = reinterpret_cast<Read>(dlsym(b, "mapped_io_read"));
    auto writer = reinterpret_cast<Check>(dlsym(b, "mapped_io_write"));
    check(reader && peer_read && writer, "resolve probes");
    if (mode == "executable_first")
        reader = mapped_io_read;
    if (mode == "plugin_first")
        writer = mapped_io_write;
    const int alias = dup(fd), independent = open("original", O_RDWR);
    check(alias >= 0 && independent >= 0, "independent file descriptors");
    if (mode == "concurrent") {
        std::atomic<bool> go{}, a_entered{}, b_entered{}, release{};
        std::thread t1([&] {
            while (!go.load()) {
            }
            check(reader(fd, &a_entered, &release, nullptr) == 0, "first reader");
        });
        std::thread t2([&] {
            while (!go.load()) {
            }
            check(peer_read(alias, &b_entered, &release, nullptr) == 0, "second reader");
        });
        go = true;
        while (!a_entered && !b_entered)
            std::this_thread::yield();
        std::this_thread::sleep_for(50ms);
        check(a_entered != b_entered && !can_lock(independent), "shared admission on concurrent first use");
        release = true;
        t1.join();
        t2.join();
    } else {
        std::atomic<bool> entered{}, release{}, started{}, finished{};
        std::thread t1([&] { check(reader(fd, &entered, &release, writer) == 0, "nested admission"); });
        while (!entered)
            std::this_thread::yield();
        std::thread t2([&] {
            started = true;
            check(writer(alias) == 0, "contending write");
            finished = true;
        });
        while (!started)
            std::this_thread::yield();
        std::this_thread::sleep_for(50ms);
        check(!finished && !can_lock(independent), "reader retains kernel lock");
        release = true;
        t1.join();
        t2.join();
    }
    check(can_lock(independent), "final unlock");
    dlclose(a);
    dlclose(b);
    if (mode != "executable_first") {
        auto pinned = dlopen(argv[2], RTLD_NOW | RTLD_NOLOAD);
        check(pinned != nullptr, "active participant remains loaded");
        dlclose(pinned);
    }
    check(mapped_io_read(fd, nullptr, nullptr, nullptr) == 0, "read after release of plugin handles");
    close(independent);
    close(alias);
    close(fd);
}
