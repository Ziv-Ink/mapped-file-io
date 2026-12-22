// Compile twice as independent embedded library copies, and once as their host.
#include "mapped_file_io.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#define EXPORT __declspec(dllexport)
static void pause_ms(unsigned ms) { Sleep(ms); }
#else
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#define EXPORT __attribute__((visibility("default")))
static void pause_ms(unsigned ms) { usleep(1000 * ms); }
#endif
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef struct {
    atomic_bool entered, release, attempting, finished;
    bool backed;
} gate;

#ifdef MFIO_EMBED_TEST
static mapped_file_status hold(const uint8_t *data, size_t n, gate *g)
{
    CHECK(n == 8 && data[0] == 'A');
    atomic_store(&g->entered, true);
    while (!atomic_load(&g->release)) pause_ms(1);
    CHECK(data[0] == 'A');
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(hold, (gate *, g));

EXPORT void run_copy(const char *path, gate *g, bool writer)
{
    const char *lock_path = getenv("MFIO_SIGNAL_LOCK_PATH");
    CHECK(lock_path ? !mapped_file_executor_set_lock_path(lock_path) : !mapped_file_executor_set_single_instance());
    mapped_file *f;
    char backup[128];
    CHECK(snprintf(backup, sizeof backup, "%s.bak", path) > 0);
    CHECK(!mapped_file_open(&f, path, g->backed ? "pair.bak" : backup));
    if (writer) {
        atomic_store(&g->attempting, true);
        if (g->backed) {
            mapped_edit_batch b = {0};

            CHECK(!mapped_edit_batch_add_overwrite(&b, 0, "Z", 1));
            CHECK(!mapped_file_execute_edit_batch(f, &b));
            mapped_edit_batch_free(&b);
        } else CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "Z", 1));
        atomic_store(&g->finished, true);
    } else {
        mapped_read_batch b = {0};

        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, hold, g));
        CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&b, hold, g));
        CHECK(!mapped_file_execute_read_batch(f, &b, 0, 2));
        mapped_read_batch_free(&b);
    }
    CHECK(!mapped_file_close(f, !g->backed));
    CHECK(!mapped_file_executor_shutdown());
}
#else
typedef struct {
    const char *path;
    gate *g;
    bool writer;
    void (*run)(const char *, gate *, bool);
#ifdef _WIN32
    HMODULE image;
    HANDLE thread;
#else
    void *image;
    pthread_t thread;
#endif
} task;

#ifdef _WIN32
static unsigned __stdcall start(void *arg)
#else
static void *start(void *arg)
#endif
{
    task *t = arg;
    t->run(t->path, t->g, t->writer);
    return 0;
}

static void launch(task *t, const char *path)
{
#ifdef _WIN32
    t->image = LoadLibraryA(path);
    CHECK(t->image);
    FARPROC symbol = GetProcAddress(t->image, "run_copy");
#else
    t->image = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!t->image) fprintf(stderr, "%s\n", dlerror());
    CHECK(t->image);
    void *symbol = dlsym(t->image, "run_copy");
#endif
    CHECK(symbol && sizeof symbol == sizeof t->run);
    memcpy(&t->run, &symbol, sizeof symbol);
#ifdef _WIN32
    t->thread = (HANDLE)_beginthreadex(nullptr, 0, start, t, 0, nullptr);
    CHECK(t->thread);
#else
    CHECK(!pthread_create(&t->thread, nullptr, start, t));
#endif
}

static void join(task *t)
{
#ifdef _WIN32
    CHECK(WaitForSingleObject(t->thread, 10000) == WAIT_OBJECT_0);
    CHECK(CloseHandle(t->thread) && FreeLibrary(t->image));
#else
    CHECK(!pthread_join(t->thread, nullptr) && !dlclose(t->image));
#endif
}

static void seed(const char *path)
{
    FILE *fp = fopen(path, "wbx");
    CHECK(fp && fputs("ABCDEFGH", fp) >= 0 && !fclose(fp));
}

int main(int argc, char **argv)
{
    CHECK(argc == 4);
    gate g = {.backed = !strcmp(argv[3], "backup")};
    bool different = !strcmp(argv[3], "different");
    task a = {.path = different ? "a1.bin" : (g.backed ? "pair.bin" : "a2.bin"), .g = &g};
    task b = {.path = different ? "b1.bin" : a.path, .g = &g, .writer = true};
    bool alias = !strcmp(argv[3], "hardlink");
#ifndef _WIN32
    bool symbolic = !strcmp(argv[3], "symlink");
    alias |= symbolic;
#endif
    if (alias) {
#ifdef _WIN32
        a.path = "original-link.bin";
        b.path = "other-link.bin";
#else
        a.path = symbolic ? "sym-input.bin" : "original-link.bin";
        b.path = symbolic ? "sym-ref.bin" : "other-link.bin";
#endif
    }
    seed(a.path);
    if (g.backed) seed("pair.bak");
    if (alias) {
#ifdef _WIN32
        CHECK(CreateHardLinkA(b.path, a.path, nullptr));
#else
        CHECK(!(symbolic ? symlink(a.path, b.path) : link(a.path, b.path)));
#endif
    }
    if (different) seed(b.path);
    launch(&a, argv[1]);
    while (!atomic_load(&g.entered)) pause_ms(1);
    launch(&b, argv[2]);
    CHECK(a.run != b.run);
    while (!atomic_load(&g.attempting)) pause_ms(1);
#ifdef _WIN32
    if (different) while (!atomic_load(&g.finished)) pause_ms(1);
    else
#endif
    {
        pause_ms(50);
        CHECK(!atomic_load(&g.finished));
    }
    atomic_store(&g.release, true);
    join(&a);
    join(&b);
    FILE *fp = fopen(b.path, "rb");
    CHECK(fp && fgetc(fp) == 'Z' && !fclose(fp));
    if (g.backed) {
        char bytes[8];
        fp = fopen("pair.bak", "rb");
        CHECK(fp && fread(bytes, 1, sizeof bytes, fp) == sizeof bytes);
        CHECK(!memcmp(bytes, "ZBCDEFGH", sizeof bytes) && !fclose(fp) && !remove("pair.bak"));
    }
    CHECK(!remove(a.path));
    if (different || alias) CHECK(!remove(b.path));
    puts("PASS two independent plugin images");
}
#endif
