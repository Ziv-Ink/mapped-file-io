// Linux plugin integration without an uninstrumented language runtime.
#define _POSIX_C_SOURCE 200809L
#include "mapped_file_io.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
typedef void (*observer)(const uint8_t *, size_t);
typedef struct {
    void *handle;
    int (*read)(const char *, observer);
    int (*patch)(const char *, uint8_t);
    int (*early)(const char *), (*control)(const char *), (*empty)(const char *);
    int (*resize)(const char *), (*atomic)(const char *), (*fault)(const char *);
} plugin;

static void symbol(void *handle, const char *name, void *out, size_t size)
{
    void *address = dlsym(handle, name);
    CHECK(address && size == sizeof address);
    memcpy(out, &address, size);
}

static plugin load(const char *path)
{
    plugin p = {.handle = dlopen(path, RTLD_NOW | RTLD_LOCAL)};
    CHECK(p.handle);
#define LOAD(field, name) symbol(p.handle, "plugin_" name, &p.field, sizeof p.field)
    LOAD(read, "read");
    LOAD(patch, "patch");
    LOAD(early, "early");
    LOAD(control, "control");
    LOAD(empty, "empty_write");
    LOAD(resize, "resize");
    LOAD(atomic, "atomic");
    LOAD(fault, "fault");
#undef LOAD
    return p;
}

static char path[] = "native-plugins-XXXXXX";
static plugin first, second;
static pthread_barrier_t discovery;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
static bool entered, release_reader, writer_started, writer_finished;
static const uint8_t *shared_view;
static size_t shared_length;

static void *first_read(void *arg)
{
    plugin *p = arg;
    int result = pthread_barrier_wait(&discovery);
    CHECK(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
    CHECK(p->read(path, nullptr) == MAPPED_FILE_OK);
    return nullptr;
}

static void hold(const uint8_t *data, size_t size)
{
    CHECK(second.patch(path, 99) == MAPPED_FILE_NESTED);
    CHECK(pthread_mutex_lock(&mutex) == 0);
    shared_view = data;
    shared_length = size;
    entered = true;
    CHECK(pthread_cond_broadcast(&condition) == 0);
    while (!release_reader) CHECK(pthread_cond_wait(&condition, &mutex) == 0);
    CHECK(pthread_mutex_unlock(&mutex) == 0);
}

static void inspect(const uint8_t *data, size_t size)
{
    CHECK(data == shared_view && size == shared_length && size == 8192);
}

static void *reading(void *unused)
{
    (void)unused;
    CHECK(first.read(path, hold) == MAPPED_FILE_OK);
    return nullptr;
}

static void *writing(void *unused)
{
    (void)unused;
    CHECK(pthread_mutex_lock(&mutex) == 0);
    writer_started = true;
    CHECK(pthread_cond_broadcast(&condition) == 0 && pthread_mutex_unlock(&mutex) == 0);
    CHECK(second.patch(path, 'A') == MAPPED_FILE_OK);
    CHECK(pthread_mutex_lock(&mutex) == 0);
    writer_finished = true;
    CHECK(pthread_cond_broadcast(&condition) == 0 && pthread_mutex_unlock(&mutex) == 0);
    return nullptr;
}

static void shared_access(void)
{
    pthread_t reader, writer;
    CHECK(pthread_create(&reader, nullptr, reading, nullptr) == 0);
    CHECK(pthread_mutex_lock(&mutex) == 0);
    while (!entered) CHECK(pthread_cond_wait(&condition, &mutex) == 0);
    CHECK(pthread_mutex_unlock(&mutex) == 0);
    CHECK(second.read(path, inspect) == MAPPED_FILE_OK);
    CHECK(pthread_create(&writer, nullptr, writing, nullptr) == 0);
    CHECK(pthread_mutex_lock(&mutex) == 0);
    while (!writer_started) CHECK(pthread_cond_wait(&condition, &mutex) == 0);
    struct timespec until;
    CHECK(clock_gettime(CLOCK_REALTIME, &until) == 0);
    until.tv_nsec += 100000000;
    if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; ++until.tv_sec; }
    while (!writer_finished) {
        int rc = pthread_cond_timedwait(&condition, &mutex, &until);
        if (rc == ETIMEDOUT) break;
        CHECK(rc == 0);
    }
    CHECK(!writer_finished);
    release_reader = true;
    CHECK(pthread_cond_broadcast(&condition) == 0 && pthread_mutex_unlock(&mutex) == 0);
    CHECK(pthread_join(reader, nullptr) == 0 && pthread_join(writer, nullptr) == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 6);
    int fd = mkstemp(path);
    CHECK(fd >= 0 && ftruncate(fd, 8192) == 0);
    fputs("Loading plugins\n", stderr);
    first = load(argv[2]);
    fputs("Loaded first plugin\n", stderr);
    second = load(argv[3]);
    fputs("Loaded second plugin; starting dispatcher discovery\n", stderr);
    if (strcmp(argv[1], "race") == 0) {
        pthread_t a, b;
        CHECK(pthread_barrier_init(&discovery, nullptr, 2) == 0);
        CHECK(pthread_create(&a, nullptr, first_read, &first) == 0);
        CHECK(pthread_create(&b, nullptr, first_read, &second) == 0);
        CHECK(pthread_join(a, nullptr) == 0 && pthread_join(b, nullptr) == 0);
        CHECK(pthread_barrier_destroy(&discovery) == 0);
    } else CHECK(first.read(path, nullptr) == MAPPED_FILE_OK);
    fputs("Finished dispatcher discovery; loading incompatible plugin\n", stderr);
    plugin incompatible = load(argv[5]);
    fputs("Loaded incompatible plugin\n", stderr);
    CHECK(incompatible.read(path, nullptr) == MAPPED_FILE_UNAVAILABLE);
    fputs("Exercising shared access\n", stderr);
    shared_access();
    char bytes[6];
    CHECK(pread(fd, bytes, 1, 0) == 1 && bytes[0] == 'A');
    CHECK(dlclose(first.handle) == 0);
    fputs("Exercising the pinned owner after unloading the first plugin\n", stderr);
    plugin third = load(argv[4]);
    CHECK(third.early(path) == MAPPED_FILE_OK && third.control(path) == MAPPED_FILE_OK);
    struct stat before, after;
    CHECK(fstat(fd, &before) == 0 && third.empty(path) == MAPPED_FILE_OK && fstat(fd, &after) == 0);
    CHECK(after.st_mtim.tv_sec == before.st_mtim.tv_sec && after.st_mtim.tv_nsec == before.st_mtim.tv_nsec);
    CHECK(second.resize(path) == MAPPED_FILE_OK && third.atomic(path) == MAPPED_FILE_OK);
    CHECK(pread(fd, bytes, sizeof bytes, 0) == sizeof bytes && !memcmp(bytes, "ab1234", sizeof bytes));
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(third.fault(path) == MAPPED_FILE_FAULT);
        CHECK(pwrite(fd, "renewed", 7, 0) == 7);
    }
    CHECK(second.read(path, nullptr) == MAPPED_FILE_OK);
    CHECK(dlclose(incompatible.handle) == 0 && dlclose(third.handle) == 0 && dlclose(second.handle) == 0);
    CHECK(close(fd) == 0 && unlink(path) == 0);
    fputs("Plugin checks and cleanup finished\n", stderr);
    return 0;
}
