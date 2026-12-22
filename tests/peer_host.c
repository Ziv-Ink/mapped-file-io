#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
typedef struct {
    bool owner;
    const char *prefix, *guard;
    int (*run)(const char *, bool, const char *);
    int result;
} member;

static void *start(void *arg)
{
    member *m = arg;
    m->result = m->run(m->prefix, m->owner, m->guard);
    return nullptr;
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    char dir[] = "mfio-pair-XXXXXX";
    CHECK(mkdtemp(dir));
    char base[PATH_MAX], prefix[PATH_MAX + sizeof "/data"];
    CHECK(realpath(dir, base));
    int length = snprintf(prefix, sizeof prefix, "%s/data", base);
    CHECK(length > 0 && (size_t)length < sizeof prefix);
    const char *lock_path = getenv("MFIO_SIGNAL_LOCK_PATH");
    CHECK(lock_path && lock_path[0] == '/');
    char guard[PATH_MAX + sizeof ".pair-XXXXXX"];
    length = snprintf(guard, sizeof guard, "%s.pair-XXXXXX", lock_path);
    CHECK(length > 0 && (size_t)length < sizeof guard);
    int fd = mkstemp(guard);
    CHECK(fd >= 0 && !close(fd));
    void *handles[2];
    pthread_t ids[2];
    member pair[2] = {};
    for (int i = 0; i < 2; ++i) {
        handles[i] = dlopen(argv[1 + i], RTLD_NOW | RTLD_LOCAL);
        if (!handles[i]) fprintf(stderr, "%s\n", dlerror());
        CHECK(handles[i]);
        void *sym = dlsym(handles[i], "run_loaded");
        CHECK(sym && sizeof sym == sizeof pair[i].run);
        memcpy(&pair[i].run, &sym, sizeof sym);
        pair[i].prefix = prefix;
        pair[i].guard = guard;
        pair[i].owner = i == 0;
        CHECK(!pthread_create(&ids[i], nullptr, start, &pair[i]));
    }
    CHECK(pair[0].run != pair[1].run);
    for (int i = 0; i < 2; ++i) {
        CHECK(!pthread_join(ids[i], nullptr));
        CHECK(!pair[i].result);
        CHECK(!dlclose(handles[i]));
    }
    CHECK(!unlink(guard) && !rmdir(dir));
    puts("PASS paired read and edit faults and serialized backup cleanup");
}
