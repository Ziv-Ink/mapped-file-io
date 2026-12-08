#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "mapped_file_io.h"

#if defined(MAPPED_FILE_IO_TEST_HOOKS)
#include "test_hooks.h"
static int (*observe_hook)(mapped_test_point, void *);
static void *hook_state;

static void set_hook(int (*observe)(mapped_test_point, void *), void *state)
{
    observe_hook = observe;
    hook_state = state;
}

int mapped_test_hook(mapped_test_point point, const void *address, size_t size)
{
    (void)address;
    (void)size;
    return observe_hook ? observe_hook(point, hook_state) : 0;
}
#endif

typedef struct {
    mapped_read_scope_state *(*read_enter)(const char *, mapped_status *, mapped_read_scope_state *);
    void (*read_leave)(mapped_read_scope_state *);
#if defined(_WIN32)
    int (*read_filter)(const struct _EXCEPTION_POINTERS *, const mapped_read_scope_state *);
#else
    const uint8_t *(*read_arm)(mapped_read_scope_state *);
#endif
    int (*begin)(const char *);
    int (*write)(int64_t, const uint8_t *, size_t);
    int (*insert)(int64_t, const uint8_t *, size_t);
    int (*erase)(int64_t, size_t);
    int (*end)(void);
    int (*atomic_write)(const char *, int64_t, const uint8_t *, size_t);
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    void (*hook)(int (*)(mapped_test_point, void *), void *);
#endif
} plugin_api;

#if defined(MAPPED_IO_TEST_PLUGIN) || defined(MAPPED_IO_TEST_HOST)
static const plugin_api own_api = {
    mapped_read_scope_enter, mapped_read_scope_leave,
#if defined(_WIN32)
    mapped_read_scope_filter,
#else
    mapped_read_scope_arm,
#endif
    mapped_write_begin, mapped_write, mapped_insert, mapped_erase, mapped_write_end,
    mapped_atomic_write
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    , set_hook
#endif
};
#endif

#if defined(MAPPED_IO_TEST_PLUGIN)
#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
const plugin_api *mapped_test_plugin_api(void)
{
    return &own_api;
}
#else
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>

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

#if defined(_WIN32)
#define PLUGIN_READ_SCOPE(api, path, status, ...) \
    MAPPED_READ_SCOPE_DETAIL((api)->read_enter, (api)->read_leave, (api)->read_filter, \
                             path, status, __VA_ARGS__)
#else
#define PLUGIN_READ_SCOPE(api, path, status, ...) \
    MAPPED_READ_SCOPE_DETAIL((api)->read_enter, (api)->read_leave, (api)->read_arm, \
                             path, status) __VA_ARGS__
#endif

static const plugin_api *load_plugin(const char *path, module_handle *module)
{
#if defined(MAPPED_IO_TEST_HOST)
    if (strcmp(path, "@host") == 0) {
        *module = NULL;
        return &own_api;
    }
#endif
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
    if (!module) {
        return;
    }
#if defined(_WIN32)
    CHECK(FreeLibrary(module));
#else
    CHECK(dlclose(module) == 0);
#endif
}

static void lock_gate(void)
{
#if defined(_WIN32)
    AcquireSRWLockExclusive(&gate_mutex);
#else
    CHECK(pthread_mutex_lock(&gate_mutex) == 0);
#endif
}

static void notify_gate(void)
{
#if defined(_WIN32)
    WakeAllConditionVariable(&gate_changed);
#else
    CHECK(pthread_cond_broadcast(&gate_changed) == 0);
#endif
}

static void wait_gate(void)
{
#if defined(_WIN32)
    CHECK(SleepConditionVariableSRW(&gate_changed, &gate_mutex, 5000, 0));
#else
    CHECK(pthread_cond_wait(&gate_changed, &gate_mutex) == 0);
#endif
}

static void unlock_gate(void)
{
#if defined(_WIN32)
    ReleaseSRWLockExclusive(&gate_mutex);
#else
    CHECK(pthread_mutex_unlock(&gate_mutex) == 0);
#endif
}

static void wait_for_both(unsigned *arrived)
{
    lock_gate();
    ++*arrived;
    notify_gate();
    while (*arrived != 2) {
        wait_gate();
    }
    unlock_gate();
}

#if defined(MAPPED_FILE_IO_TEST_HOOKS)
typedef enum {
    NORMAL, FIRST_WINNER, SECOND_WINNER, RETRY_START, LISTENER_FAILURE, DELAYED_JOIN, DELAYED_ACCEPT,
    BIND_COLLISION
} startup_case;
typedef struct {
    unsigned discoveries;
    unsigned starts;
    bool force_winner;
    bool force_loser;
    bool fail_start;
    bool fail_listener;
    bool listener_failed;
    bool listener_retried;
    bool reply_sent;
    bool delay_peer_check;
    bool delay_accept;
} startup_probe;

static startup_probe probes[3];
static bool winner_bound, loser_discovering;
#if defined(__APPLE__)
static bool client_connected;
static bool force_bind_collision, bind_collision_seen;
#endif

static int observe_startup(mapped_test_point point, void *opaque)
{
    startup_probe *probe = opaque;
    int result = 0;
#if defined(__APPLE__)
    bool delay = false;
    if (point == TEST_LISTENER_WAIT && probe->delay_accept) {
        lock_gate();
        if (!client_connected) {
            while (!client_connected) {
                wait_gate();
            }
            delay = true;
        }
        unlock_gate();
    } else if (point == TEST_DISPATCHER_CONNECTED && probes[0].delay_accept) {
        lock_gate();
        client_connected = true;
        notify_gate();
        unlock_gate();
    }
    if (point == TEST_BEFORE_PEER_CHECK && probe->delay_peer_check) {
        lock_gate();
        while (!probes[0].reply_sent) {
            wait_gate();
        }
        unlock_gate();
        delay = true;
    }
    if (delay) {
        const struct timespec pause = {.tv_nsec = 50000000};
        nanosleep(&pause, NULL);
    }
#endif
    lock_gate();
#if defined(__APPLE__)
    if (point == TEST_DISPATCHER_BIND && force_bind_collision && probe->force_loser) {
        bind_collision_seen = true;
        notify_gate();
        result = -EEXIST;
    }
#endif
    if (point == TEST_DISCOVER) {
        ++probe->discoveries;
        if (probe->force_loser) {
            while (!winner_bound) {
                wait_gate();
            }
            loser_discovering = true;
            notify_gate();
        }
    } else if (point == TEST_LISTENER_START) {
        ++probe->starts;
        if (probe->force_winner) {
            winner_bound = true;
            notify_gate();
            while (!loser_discovering) {
                wait_gate();
            }
#if defined(__APPLE__)
            while (force_bind_collision && !bind_collision_seen) {
                wait_gate();
            }
#endif
        }
        if (probe->fail_start && probe->starts == 1) {
            result = -1;
        }
    } else if (point == TEST_LISTENER_WAIT && probe->fail_listener) {
        if (!probe->listener_failed) {
            probe->listener_failed = true;
#if defined(_WIN32)
            result = -ERROR_GEN_FAILURE;
#else
            result = -EIO;
#endif
        } else {
            probe->listener_retried = true;
            notify_gate();
        }
#if defined(_WIN32)
    } else if (point == TEST_LISTENER_RESET && probe->fail_listener && !probe->listener_retried) {
        result = -ERROR_GEN_FAILURE;
#endif
    } else if (point == TEST_DISPATCHER_SENT) {
        probe->reply_sent = true;
        notify_gate();
    }
    unlock_gate();
    return result;
}

static mapped_status count_read(const plugin_api *api, const char *path, unsigned *calls)
{
    mapped_status status;
    PLUGIN_READ_SCOPE(api, path, status, {
        CHECK(mapped_size > 0 && mapped_data[0] == 'R');
        ++*calls;
    });
    return status;
}

static startup_case parse_startup_case(const char *name)
{
    if (strcmp(name, "first_wins") == 0) {
        return FIRST_WINNER;
    }
    if (strcmp(name, "second_wins") == 0) {
        return SECOND_WINNER;
    }
    if (strcmp(name, "retry_start") == 0) {
        return RETRY_START;
    }
    if (strcmp(name, "listener_failure") == 0) {
        return LISTENER_FAILURE;
    }
    if (strcmp(name, "delayed_join") == 0) {
        return DELAYED_JOIN;
    }
    if (strcmp(name, "delayed_accept") == 0) {
        return DELAYED_ACCEPT;
    }
    if (strcmp(name, "bind_collision") == 0) {
        return BIND_COLLISION;
    }
    CHECK(strcmp(name, "host") == 0);
    return NORMAL;
}

static void prepare_startup(const plugin_api *first, const plugin_api *second,
                            const char *path, startup_case test)
{
    probes[0].force_winner = test == FIRST_WINNER || test == BIND_COLLISION;
    probes[0].force_loser = test == SECOND_WINNER;
    probes[1].force_winner = test == SECOND_WINNER;
    probes[1].force_loser = test == FIRST_WINNER || test == BIND_COLLISION;
#if defined(__APPLE__)
    force_bind_collision = test == BIND_COLLISION;
#endif
    probes[0].fail_start = test == RETRY_START;
    probes[0].fail_listener = test == LISTENER_FAILURE;
    probes[0].delay_accept = test == DELAYED_ACCEPT;
    probes[1].delay_peer_check = test == DELAYED_JOIN;
    first->hook(observe_startup, &probes[0]);
    second->hook(observe_startup, &probes[1]);
    if (test == RETRY_START) {
        unsigned calls = 0;
        CHECK(count_read(first, path, &calls) == MAPPED_ERR_IO && calls == 0);
        CHECK(count_read(first, path, &calls) == MAPPED_OK && calls == 1);
    }
    if (test == LISTENER_FAILURE || test == DELAYED_JOIN || test == DELAYED_ACCEPT) {
        unsigned calls = 0;
        CHECK(count_read(first, path, &calls) == MAPPED_OK && calls == 1);
    }
    if (test == LISTENER_FAILURE) {
        lock_gate();
        while (!probes[0].listener_retried) {
            wait_gate();
        }
        unlock_gate();
    }
}
#endif

typedef struct {
    const plugin_api *api;
    const char *path;
    uintptr_t address;
} reader_job;

#if defined(_WIN32)
static DWORD WINAPI first_call(void *opaque)
#else
static void *first_call(void *opaque)
#endif
{
    static unsigned ready;
    static unsigned arrived;
    reader_job *job = opaque;
    wait_for_both(&ready);
    mapped_status status;
    PLUGIN_READ_SCOPE(job->api, job->path, status, {
        CHECK(mapped_size != 0 && mapped_data[0] == 'R');
        job->address = (uintptr_t)mapped_data;
        wait_for_both(&arrived);
    });
    if (status != MAPPED_OK) {
        fprintf(stderr, "joining read returned %d\n", status);
    }
    CHECK(status == MAPPED_OK);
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

static void cause_mapping_fault(const uint8_t *data, size_t size, const int *fd)
{
#if defined(_WIN32)
    (void)fd;
    const ULONG_PTR parameters[] = {0, (ULONG_PTR)(data + size - 1), ERROR_READ_FAULT};
    RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, parameters);
#else
    CHECK(ftruncate(*fd, (off_t)(size / 3)) == 0);
    const uint8_t byte = *(const volatile uint8_t *)(data + size - 1);
    (void)byte;
#endif
    CHECK(0);
}

static void check_write(const plugin_api *api, const char *path, size_t size)
{
    mapped_status status;
    PLUGIN_READ_SCOPE(api, path, status, {
        CHECK(mapped_size == size && mapped_data[0] == 'Z' && mapped_data[1] == 'Y');
    });
    CHECK(status == MAPPED_OK);
}

int main(int argc, char **argv)
{
    CHECK(argc == 4 || argc == 5);
    module_handle modules[3];
    const plugin_api *first = load_plugin(argv[1], &modules[0]);
    const plugin_api *second = load_plugin(argv[2], &modules[1]);
    CHECK(first->read_enter != second->read_enter);

    const size_t page = page_size();
    char path[80];
    CHECK(snprintf(path, sizeof(path), "mapped-loader-%u.bin", process_id()) > 0);
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL && fputc('R', file) == 'R');
    CHECK(fseek(file, (long)(3 * page - 1), SEEK_SET) == 0 && fputc(0, file) == 0);
    CHECK(fclose(file) == 0);

#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    CHECK(argc == 5);
    const startup_case test = parse_startup_case(argv[4]);
    prepare_startup(first, second, path, test);
#endif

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
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    CHECK(probes[0].discoveries == (test == RETRY_START ? 2U : 1U) && probes[1].discoveries == 1);
    CHECK(probes[0].starts + probes[1].starts == (test == RETRY_START ? 2U : 1U));
    if (test != NORMAL) {
        CHECK(probes[test == SECOND_WINNER ? 1 : 0].starts == (test == RETRY_START ? 2U : 1U));
    }
#endif

#if defined(_WIN32)
    const int *fault_file = NULL;
    const size_t expected_size = 3 * page;
#else
    const int fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    const int *fault_file = &fd;
    const size_t expected_size = page;
#endif
    mapped_status read_status;
    PLUGIN_READ_SCOPE(first, path, read_status, {
        cause_mapping_fault(mapped_data, mapped_size, fault_file);
    });
    CHECK(read_status == MAPPED_ERR_MAPPING_FAULT);
#if !defined(_WIN32)
    CHECK(close(fd) == 0);
#endif
    const uint8_t update = 'Z';
    CHECK(first->begin(path) == MAPPED_OK);
    CHECK(second->write(0, &update, 1) == MAPPED_OK);
    CHECK(second->insert(0, &update, 1) == MAPPED_OK);
    CHECK(first->erase(1, 1) == MAPPED_OK);
    CHECK(second->end() == MAPPED_OK);
    CHECK(second->atomic_write(path, 1, (const uint8_t *)"Y", 1) == MAPPED_OK);
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    CHECK(probes[0].discoveries == (test == RETRY_START ? 2U : 1U) && probes[1].discoveries == 1);
#endif

    CHECK(first->begin(path) == MAPPED_OK);
    unload_plugin(modules[0]);
    unload_plugin(modules[1]);
    const plugin_api *third = load_plugin(argv[3], &modules[2]);
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    third->hook(observe_startup, &probes[2]);
#endif
    CHECK(third->write(0, &update, 1) == MAPPED_OK);
    CHECK(third->end() == MAPPED_OK);
    check_write(third, path, expected_size);
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    CHECK(probes[2].discoveries == 1 && probes[2].starts == 0);
#endif
    first = load_plugin(argv[1], &modules[0]);
    second = load_plugin(argv[2], &modules[1]);
    check_write(first, path, expected_size);
    check_write(second, path, expected_size);
    unload_plugin(modules[0]);
    unload_plugin(modules[1]);
    unload_plugin(modules[2]);
    CHECK(remove(path) == 0);
    return 0;
}
#endif
