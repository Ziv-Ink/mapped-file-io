#include <string>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
using Read = int (*)(int, std::atomic<int> *, std::atomic<int> *);
using Write = int (*)(int, int, std::atomic<int> *, std::atomic<int> *);
struct Library {
    void *handle;
    Read read;
    Write write;
};
void require(bool b, const char *msg) {
    if (!b) {
        fprintf(stderr, "FAIL %s errno=%d\n", msg, errno);
        exit(2);
    }
}
Library load(const char *path) {
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h)
        fprintf(stderr, "%s\n", dlerror());
    require(h, "dlopen");
    Library lib{h, reinterpret_cast<Read>(dlsym(h, "probe_read")),
                reinterpret_cast<Write>(dlsym(h, "probe_write"))};
    require(lib.read && lib.write, "probe exports");
    return lib;
}
int fixture(const char *dir, const char *name) {
    std::string p = std::string(dir) + "/" + name;
    int fd = open(p.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    require(fd >= 0, "open");
    char data[8192];
    memset(data, 7, sizeof(data));
    require(write(fd, data, sizeof(data)) == sizeof(data), "write");
    return fd;
}
int reopen(const char *dir, const char *name) {
    std::string p = std::string(dir) + "/" + name;
    int fd = open(p.c_str(), O_RDWR);
    require(fd >= 0, "reopen");
    return fd;
}
void await(std::atomic<int> &v) {
    for (int i = 0; i < 5000 && !v.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(v.load(), "await");
}
bool exclusive(int fd) {
    struct flock l{};
    l.l_type = F_WRLCK;
    l.l_whence = SEEK_SET;
    int result = fcntl(fd, F_OFD_SETLK, &l);
    if (!result) {
        l.l_type = F_UNLCK;
        require(!fcntl(fd, F_OFD_SETLK, &l), "unlock competitor");
        return true;
    }
    require(errno == EAGAIN || errno == EACCES, "expected lock conflict");
    return false;
}
void brief_delay() { std::this_thread::sleep_for(std::chrono::milliseconds(150)); }
int main(int argc, char **argv) {
    require(argc == 4, "mode and two instrumented plugins");
    const char *mode = argv[1];
    const char *files = ".";
    Library a = load(argv[2]), b = load(argv[3]);
    int original = fixture(files, "original"), backup = fixture(files, "backup"),
        competitor = reopen(files, "original"), backup_comp = reopen(files, "backup");
    if (!strncmp(mode, "nested", 6)) {
        using Operation = int (*)(int, const char *, int);
        using Nested = int (*)(int, const char *, int, Operation);
        auto operation = reinterpret_cast<Operation>(dlsym(b.handle, "probe_operation"));
        auto nested = reinterpret_cast<Nested>(dlsym(a.handle, "probe_nested"));
        require(operation && nested, "resolve nested probes");
        char path[512];
        snprintf(path, sizeof(path), "%s/original", files);
        require(nested(original, path, atoi(mode + 6), operation) == EINPROGRESS,
                "nested unused-image rejection");
        char value = 0;
        require(pread(original, &value, 1, 0) == 1 && value == 7 && exclusive(competitor),
                "nested unchanged and lock released");
        printf("PASS %s unused image rejects before lock or mutation\n", mode);
        return 0;
    }
    for (int use_dup : {0, 1})
        for (int scenario = 0; scenario < 4; ++scenario) {
            // 0 read/read; 1 read/write; 2 write/read; 3 backup/read.
            int second_fd = scenario == 3 ? backup : original;
            if (use_dup) {
                second_fd = dup(second_fd);
                require(second_fd >= 0, "dup");
            }
            int probe = scenario == 3 ? backup_comp : competitor;
            std::atomic<int> e1{0}, f1{0}, e2{0}, f2{0}, started{0};
            int r1 = -1, r2 = -1;
            std::thread t1([&] {
                r1 = scenario < 2 ? a.read(original, &e1, &f1)
                                  : a.write(original, scenario == 3 ? backup : -1, &e1, &f1);
            });
            await(e1);
            require(!exclusive(probe), "first operation owns kernel lock");
            std::thread t2([&] {
                started = 1;
                r2 = scenario == 1 ? b.write(second_fd, -1, &e2, &f2) : b.read(second_fd, &e2, &f2);
            });
            await(started);
            brief_delay();
            require(!e2, "second image waits");
            require(!exclusive(probe), "blocked call preserves first lock");
            f1 = 1;
            t1.join();
            require(!r1, "first operation success");
            await(e2);
            require(!exclusive(probe), "second operation protected");
            f2 = 1;
            t2.join();
            require(!r2 && exclusive(probe), "second operation releases lock");
            if (use_dup)
                close(second_fd);
            printf("PASS scenario=%d dup=%d\n", scenario, use_dup);
        }
    for (int use_dup : {0, 1}) {
        std::atomic<int> e1{0}, f1{0};
        int r1 = -1;
        int target = use_dup ? dup(backup) : backup;
        std::thread t1([&] { r1 = a.read(backup, &e1, &f1); });
        await(e1);
        char before = 0, after = 0;
        require(pread(original, &before, 1, 0) == 1, "before");
        require(b.write(original, target, nullptr, nullptr) == EAGAIN, "busy backup admission rejects");
        require(pread(original, &after, 1, 0) == 1 && after == before, "failed admission no mutation");
        require(!exclusive(backup_comp), "failed admission preserves existing lock");
        f1 = 1;
        t1.join();
        require(!r1 && exclusive(backup_comp), "existing call success");
        if (use_dup)
            close(target);
        printf("PASS failed backup admission dup=%d\n", use_dup);
    }
    close(backup_comp);
    close(competitor);
    close(original);
    close(backup);
    puts("PASS all multi-image cases");
}
