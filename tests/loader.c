#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "mapped_file_io.h"

typedef struct {
    int (*read)(const char *, mapped_read_callback, void *);
    int (*begin)(const char *);
    int (*write)(int64_t, const uint8_t *, size_t);
    int (*end)(void);
} plugin_api;

#if defined(MAPPED_IO_TEST_PLUGIN)
#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
const plugin_api *mapped_test_plugin_api(void)
{
    static const plugin_api api = {mapped_read, mapped_write_begin, mapped_write, mapped_write_end};
    return &api;
}
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
typedef HMODULE module_handle;
typedef HANDLE worker_handle;
static SRWLOCK gate_mutex = SRWLOCK_INIT;
static CONDITION_VARIABLE gate_changed = CONDITION_VARIABLE_INIT;
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/vm_page_size.h>
#endif
typedef void *module_handle;
typedef pthread_t worker_handle;
static pthread_mutex_t gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_changed = PTHREAD_COND_INITIALIZER;
#endif

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

static const plugin_api *load_plugin(const char *path, module_handle *module)
{
    const plugin_api *(*getter)(void);
#if defined(_WIN32)
    *module = LoadLibraryA(path);
    CHECK(*module != NULL);
    const FARPROC symbol = GetProcAddress(*module, "mapped_test_plugin_api");
#else
    *module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!*module) {
        fprintf(stderr, "%s\n", dlerror());
        exit(1);
    }
    void *symbol = dlsym(*module, "mapped_test_plugin_api");
#endif
    CHECK(symbol != NULL);
    _Static_assert(sizeof(getter) == sizeof(symbol), "loader pointer size");
    memcpy(&getter, &symbol, sizeof(getter));
    const plugin_api *api = getter();
    CHECK(api != NULL);
    return api;
}

static void unload_plugin(module_handle module)
{
#if defined(_WIN32)
    CHECK(FreeLibrary(module));
#else
    CHECK(dlclose(module) == 0);
#endif
}

static void wait_for_both(unsigned *arrived)
{
#if defined(_WIN32)
    AcquireSRWLockExclusive(&gate_mutex);
    ++*arrived;
    WakeAllConditionVariable(&gate_changed);
    while (*arrived != 2) {
        CHECK(SleepConditionVariableSRW(&gate_changed, &gate_mutex, 5000, 0));
    }
    ReleaseSRWLockExclusive(&gate_mutex);
#else
    CHECK(pthread_mutex_lock(&gate_mutex) == 0);
    ++*arrived;
    CHECK(pthread_cond_broadcast(&gate_changed) == 0);
    while (*arrived != 2) {
        CHECK(pthread_cond_wait(&gate_changed, &gate_mutex) == 0);
    }
    CHECK(pthread_mutex_unlock(&gate_mutex) == 0);
#endif
}

typedef struct {
    const plugin_api *api;
    const char *path;
    uintptr_t address;
} reader_job;

static int read_together(const uint8_t *data, size_t size, void *opaque)
{
    static unsigned arrived;
    reader_job *job = opaque;
    CHECK(size != 0 && data[0] == 'R');
    job->address = (uintptr_t)data;
    wait_for_both(&arrived);
    return MAPPED_OK;
}

#if defined(_WIN32)
static DWORD WINAPI first_call(void *opaque)
#else
static void *first_call(void *opaque)
#endif
{
    static unsigned ready;
    reader_job *job = opaque;
    wait_for_both(&ready);
    CHECK(job->api->read(job->path, read_together, job) == MAPPED_OK);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

static unsigned process_id(void)
{
#if defined(_WIN32)
    return GetCurrentProcessId();
#else
    return (unsigned)getpid();
#endif
}

static size_t page_size(void)
{
#if defined(_WIN32)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
#elif defined(__APPLE__)
    return vm_kernel_page_size;
#else
    const long size = sysconf(_SC_PAGESIZE);
    CHECK(size > 0);
    return (size_t)size;
#endif
}

static int cause_mapping_fault(const uint8_t *data, size_t size, void *opaque)
{
#if defined(_WIN32)
    (void)opaque;
    const ULONG_PTR parameters[] = {0, (ULONG_PTR)(data + size - 1), ERROR_READ_FAULT};
    RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, parameters);
#else
    const int fd = *(const int *)opaque;
    CHECK(ftruncate(fd, (off_t)(size / 3)) == 0);
    const uint8_t byte = *(const volatile uint8_t *)(data + size - 1);
    (void)byte;
#endif
    CHECK(0);
    return 0;
}

static int check_write(const uint8_t *data, size_t size, void *opaque)
{
    CHECK(size == *(const size_t *)opaque && data[0] == 'Z');
    return MAPPED_OK;
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    module_handle modules[2];
    const plugin_api *first = load_plugin(argv[1], &modules[0]);
    const plugin_api *second = load_plugin(argv[2], &modules[1]);
    CHECK(first->read != second->read);

    const size_t page = page_size();
    char path[80];
    CHECK(snprintf(path, sizeof(path), "mapped-loader-%u.bin", process_id()) > 0);
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL && fputc('R', file) == 'R');
    CHECK(fseek(file, (long)(3 * page - 1), SEEK_SET) == 0 && fputc(0, file) == 0);
    CHECK(fclose(file) == 0);

    reader_job jobs[] = {{first, path, 0}, {second, path, 0}};
    worker_handle threads[2];
    for (unsigned i = 0; i < 2; ++i) {
#if defined(_WIN32)
        threads[i] = CreateThread(NULL, 0, first_call, &jobs[i], 0, NULL);
        CHECK(threads[i] != NULL);
#else
        CHECK(pthread_create(&threads[i], NULL, first_call, &jobs[i]) == 0);
#endif
    }
    for (unsigned i = 0; i < 2; ++i) {
#if defined(_WIN32)
        CHECK(WaitForSingleObject(threads[i], 5000) == WAIT_OBJECT_0);
        CHECK(CloseHandle(threads[i]));
#else
        CHECK(pthread_join(threads[i], NULL) == 0);
#endif
    }
    CHECK(jobs[0].address != 0 && jobs[0].address == jobs[1].address);

#if defined(_WIN32)
    CHECK(first->read(path, cause_mapping_fault, NULL) == MAPPED_ERR_MAPPING_FAULT);
    const size_t expected_size = 3 * page;
#else
    int fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    CHECK(first->read(path, cause_mapping_fault, &fd) == MAPPED_ERR_MAPPING_FAULT);
    CHECK(close(fd) == 0);
    const size_t expected_size = page;
#endif
    const uint8_t update = 'Z';
    CHECK(first->begin(path) == MAPPED_OK);
    CHECK(second->write(0, &update, 1) == MAPPED_OK);
    CHECK(second->end() == MAPPED_OK);

    unload_plugin(modules[0]);
    unload_plugin(modules[1]);
    size_t size = expected_size;
    first = load_plugin(argv[1], &modules[0]);
    second = load_plugin(argv[2], &modules[1]);
    CHECK(first->read(path, check_write, &size) == MAPPED_OK);
    CHECK(second->read(path, check_write, &size) == MAPPED_OK);
    unload_plugin(modules[0]);
    unload_plugin(modules[1]);
    CHECK(remove(path) == 0);
    return 0;
}
#endif
