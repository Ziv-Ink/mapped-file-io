// Android loads two copies at a time with the same absolute path and SONAME.
// PluginHost unlinks each image before execution. The pin must survive host dlclose.
#ifdef MFIO_GENERATION
#include "mapped_file_io.h"
#include <stdlib.h>
__attribute__((visibility("default"))) int patch(const char *path, char value)
{
    mapped_file *f;
    if (mapped_file_executor_set_lock_path(getenv("MFIO_SIGNAL_LOCK_PATH")) ||
        mapped_file_open(&f, path, "mfio-unused.bak")) return 1;
    mapped_file_status status = mapped_file_execute_atomic_overwrite(f, 0, &value, 1);
    mapped_file_close(f, true);
    return mapped_file_executor_shutdown() || status;
}
#else
#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
typedef int (*patcher)(const char *, char);

static size_t descriptors(void)
{
    DIR *dir = opendir("/proc/self/fd");
    CHECK(dir);
    size_t n = 0;
    while (readdir(dir)) ++n;
    CHECK(!closedir(dir));
    return n;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    char scratch[] = "gen-XXXXXX";
    CHECK(mkdtemp(scratch));
    char dir[PATH_MAX], path[PATH_MAX + 12];
    CHECK(realpath(scratch, dir));
    CHECK(snprintf(path, sizeof path, "%s/plugin.so", dir) > 0);
    char data[] = "bytes-XXXXXX";
    int fd = mkstemp(data);
    CHECK(fd >= 0 && write(fd, "00000000", 8) == 8);
    patcher generations[8];
    void *images[8];
    size_t baseline = descriptors();
    for (unsigned i = 0; i < 8; ++i) {
        FILE *in = fopen(argv[1], "rb"), *out = fopen(path, "wbx");
        CHECK(in && out);
        char buffer[32768];
        size_t n;
        while ((n = fread(buffer, 1, sizeof buffer, in))) CHECK(fwrite(buffer, 1, n, out) == n);
        CHECK(!ferror(in) && !fclose(in) && !fclose(out));
        images[i] = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!images[i]) fprintf(stderr, "%s\n", dlerror());
        CHECK(images[i] && !unlink(path));
        void *symbol = dlsym(images[i], "patch");
        CHECK(symbol && sizeof symbol == sizeof(patcher));
        memcpy(&generations[i], &symbol, sizeof symbol);
        for (unsigned j = 0; j < i; ++j) CHECK(generations[j] != generations[i]);
    }
    for (int i = 7; i >= 0; --i) {
        CHECK(!generations[i](data, 'A') && !dlclose(images[i]));
    }
    for (int i = 0; i < 8; ++i) {
        char value;
        CHECK(!generations[i](data, (char)('B' + i)));
        CHECK(pread(fd, &value, 1, 0) == 1 && value == 'B' + i);
    }
    size_t after = descriptors();
    printf("generations=8 descriptors=%zu -> %zu\n", baseline, after);
    CHECK(after == baseline);
    CHECK(!close(fd) && !unlink(data) && !rmdir(dir));
    puts("PASS unlinked generations after host dlclose");
}
#endif
