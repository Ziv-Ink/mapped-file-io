// Two generations with the same filename and SONAME, as loaded by PluginHost.
#include <dlfcn.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef int (*patch_fn)(const char *, uint8_t);
typedef struct { void *handle; patch_fn patch; } generation;

static generation load_generation(const char *source, const char *path)
{
    FILE *input = fopen(source, "rb");
    FILE *output = fopen(path, "wbx");
    CHECK(input && output);
    char chunk[8192];
    size_t count;
    while ((count = fread(chunk, 1, sizeof chunk, input)) != 0)
        CHECK(fwrite(chunk, 1, count, output) == count);
    CHECK(!ferror(input) && fclose(input) == 0 && fclose(output) == 0);
    generation plugin = {.handle = dlopen(path, RTLD_NOW | RTLD_LOCAL)};
    CHECK(plugin.handle);
    void *symbol = dlsym(plugin.handle, "plugin_patch");
    CHECK(symbol && sizeof symbol == sizeof plugin.patch);
    memcpy(&plugin.patch, &symbol, sizeof symbol);
    CHECK(unlink(path) == 0);
    return plugin;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    char directory[] = "./mfio-generation-XXXXXX", path[PATH_MAX];
    CHECK(mkdtemp(directory));
    int length = snprintf(path, sizeof path, "%s/plugin.so", directory);
    CHECK(length > 0 && (size_t)length < sizeof path);
    generation first = load_generation(argv[1], path);
    generation second = load_generation(argv[1], path);
    CHECK(first.handle != second.handle);

    char data[] = "./mfio-data-XXXXXX";
    int fd = mkstemp(data);
    CHECK(fd >= 0 && write(fd, "0", 1) == 1);
    // Elect the newer generation, then drop its host handle. The older copy
    // must still be able to call the newer owner's dispatcher.
    CHECK(second.patch(data, 'B') == 0 && dlclose(second.handle) == 0);
    CHECK(first.patch(data, 'A') == 0);
    char value;
    CHECK(pread(fd, &value, 1, 0) == 1 && value == 'A');
    CHECK(dlclose(first.handle) == 0 && close(fd) == 0);
    CHECK(unlink(data) == 0 && rmdir(directory) == 0);
    return 0;
}
