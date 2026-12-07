#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(_WIN32)
#define _WIN32_WINNT 0x0602
#define WIN32_LEAN_AND_MEAN
#endif

#include "mapped_file_io.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/vm_page_size.h>
#endif
#endif

#if defined(MAPPED_FILE_IO_TEST_HOOKS)
#include "test_hooks.h"
#endif

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

enum { timeout_ms = 4000, quiet_ms = 180 };

#if defined(_WIN32)
typedef HANDLE event;
typedef HANDLE thread_handle;
typedef DWORD thread_id;
static unsigned process_id(void) { return GetCurrentProcessId(); }
static thread_id current_thread(void) { return GetCurrentThreadId(); }
static bool same_thread(thread_id left, thread_id right) { return left == right; }

static void event_init(event *value)
{
    *value = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(*value != NULL);
}

static bool event_wait(event *value, unsigned milliseconds)
{
    const DWORD status = WaitForSingleObject(*value, milliseconds);
    CHECK(status == WAIT_OBJECT_0 || status == WAIT_TIMEOUT);
    return status == WAIT_OBJECT_0;
}

static void event_set(event *value) { CHECK(SetEvent(*value)); }
static void event_destroy(event *value) { CHECK(CloseHandle(*value)); }
#else
typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    bool set;
} event;
typedef pthread_t thread_handle;
typedef pthread_t thread_id;
static unsigned process_id(void) { return (unsigned)getpid(); }
static thread_id current_thread(void) { return pthread_self(); }
static bool same_thread(thread_id left, thread_id right) { return pthread_equal(left, right) != 0; }

static void event_init(event *value)
{
    CHECK(pthread_mutex_init(&value->mutex, NULL) == 0);
    CHECK(pthread_cond_init(&value->condition, NULL) == 0);
    value->set = false;
}

static bool event_wait(event *value, unsigned milliseconds)
{
    struct timespec deadline;
    CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += milliseconds / 1000;
    deadline.tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_nsec -= 1000000000L;
        ++deadline.tv_sec;
    }

    CHECK(pthread_mutex_lock(&value->mutex) == 0);
    while (!value->set) {
        const int status = pthread_cond_timedwait(&value->condition, &value->mutex, &deadline);
        if (status == ETIMEDOUT) {
            break;
        }
        CHECK(status == 0);
    }
    const bool ready = value->set;
    CHECK(pthread_mutex_unlock(&value->mutex) == 0);
    return ready;
}

static void event_set(event *value)
{
    CHECK(pthread_mutex_lock(&value->mutex) == 0);
    value->set = true;
    CHECK(pthread_cond_broadcast(&value->condition) == 0);
    CHECK(pthread_mutex_unlock(&value->mutex) == 0);
}

static void event_destroy(event *value)
{
    CHECK(pthread_cond_destroy(&value->condition) == 0);
    CHECK(pthread_mutex_destroy(&value->mutex) == 0);
}
#endif

typedef struct {
    const char *path;
    size_t size;
    const uint8_t *view;
    thread_id caller;
    event entered;
    event finished;
    event *proceed;
    bool fault;
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    event *before_pin;
    event *resume_pin;
#endif
    int status;
    thread_handle thread;
} read_job;

#if defined(MAPPED_FILE_IO_TEST_HOOKS)
#if defined(_WIN32)
static __declspec(thread) read_job *current_read_job;
#else
static _Thread_local read_job *current_read_job;
#endif
#endif

static int job_callback(const uint8_t *data, size_t size, void *opaque)
{
    read_job *job = opaque;
    CHECK(same_thread(current_thread(), job->caller));
    CHECK(size == job->size);
    CHECK(size == 0 ? data == NULL : data[0] == 'R');
    job->view = data;
    event_set(&job->entered);
    if (job->proceed) {
        CHECK(event_wait(job->proceed, timeout_ms));
    }
    if (job->fault) {
#if defined(_WIN32)
        ULONG_PTR parameters[3] = {0, (ULONG_PTR)(data + size - 1), 0};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, parameters);
#else
        const volatile uint8_t *last = data + size - 1;
        const uint8_t byte = *last;
        (void)byte;
#endif
        CHECK(false);
    }
    return 37;
}

#if defined(_WIN32)
static DWORD WINAPI run_job(void *opaque)
#else
static void *run_job(void *opaque)
#endif
{
    read_job *job = opaque;
    job->caller = current_thread();
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
    current_read_job = job;
#endif
    job->status = mapped_read(job->path, job_callback, job);
    event_set(&job->finished);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

static void start_read_thread(read_job *job)
{
    event_init(&job->entered);
    event_init(&job->finished);
#if defined(_WIN32)
    job->thread = CreateThread(NULL, 0, run_job, job, 0, NULL);
    CHECK(job->thread != NULL);
#else
    CHECK(pthread_create(&job->thread, NULL, run_job, job) == 0);
#endif
}

static void start_job(read_job *job, const char *path, size_t size, event *proceed, bool fault)
{
    *job = (read_job){.path = path, .size = size, .proceed = proceed, .fault = fault};
    start_read_thread(job);
}

static void finish_job(read_job *job, int expected)
{
    CHECK(event_wait(&job->finished, timeout_ms));
#if defined(_WIN32)
    CHECK(WaitForSingleObject(job->thread, timeout_ms) == WAIT_OBJECT_0);
    CHECK(CloseHandle(job->thread));
#else
    CHECK(pthread_join(job->thread, NULL) == 0);
#endif
    if (job->status != expected) {
        fprintf(stderr, "read returned %d, expected %d\n", job->status, expected);
    }
    CHECK(job->status == expected);
    event_destroy(&job->entered);
    event_destroy(&job->finished);
}

typedef struct {
    const char *path;
    event started;
    event finished;
    int status;
    thread_handle thread;
} write_job;

#if defined(_WIN32)
static DWORD WINAPI run_writer(void *opaque)
#else
static void *run_writer(void *opaque)
#endif
{
    write_job *job = opaque;
    const uint8_t byte = 'R';
    CHECK(mapped_write(0, &byte, 1) == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_insert(0, &byte, 1) == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_erase(0, 1) == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_write_end() == MAPPED_ERR_NO_WRITE_SESSION);
    event_set(&job->started);
    job->status = mapped_write_begin(job->path);
    if (job->status == MAPPED_OK) {
        (void)mapped_insert(0, &byte, 1);
        job->status = mapped_write_end();
    }
    event_set(&job->finished);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

static void start_writer(write_job *job, const char *path)
{
    job->path = path;
    event_init(&job->started);
    event_init(&job->finished);
#if defined(_WIN32)
    job->thread = CreateThread(NULL, 0, run_writer, job, 0, NULL);
    CHECK(job->thread != NULL);
#else
    CHECK(pthread_create(&job->thread, NULL, run_writer, job) == 0);
#endif
    CHECK(event_wait(&job->started, timeout_ms));
}

static void finish_writer(write_job *job)
{
    CHECK(event_wait(&job->finished, timeout_ms));
#if defined(_WIN32)
    CHECK(WaitForSingleObject(job->thread, timeout_ms) == WAIT_OBJECT_0);
    CHECK(CloseHandle(job->thread));
#else
    CHECK(pthread_join(job->thread, NULL) == 0);
#endif
    if (job->status != MAPPED_OK) {
        fprintf(stderr, "write returned %d\n", job->status);
    }
    CHECK(job->status == MAPPED_OK);
    event_destroy(&job->started);
    event_destroy(&job->finished);
}

static void make_file(char *path, size_t path_size, unsigned index, size_t size)
{
    const int written = snprintf(path, path_size, "mapped-test-%u-%u.bin", process_id(), index);
    CHECK(written > 0 && (size_t)written < path_size);
    FILE *file = fopen(path, "wb");
    CHECK(file);
    while (size-- != 0) {
        CHECK(fputc('R', file) == 'R');
    }
    CHECK(fclose(file) == 0);
}

static int count_read(const uint8_t *data, size_t size, void *opaque)
{
    int *calls = opaque;
    ++*calls;
    CHECK(size == 0 ? data == NULL : data[0] == 'R');
    return 37;
}

static int recursive_read(const uint8_t *data, size_t size, void *opaque)
{
    (void)data;
    (void)size;
    int calls = 0;
    CHECK(mapped_read(opaque, count_read, &calls) == MAPPED_ERR_REENTRANT);
    CHECK(mapped_write_begin(opaque) == MAPPED_ERR_REENTRANT);
    CHECK(calls == 0);
    return MAPPED_OK;
}

static void test_basic(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 0);
    int calls = 0;
    CHECK(mapped_read(path, count_read, &calls) == 37);
    CHECK(calls == 1);
    CHECK(mapped_read(path, recursive_read, path) == MAPPED_OK);
    CHECK(mapped_read(".", count_read, &calls) == MAPPED_ERR_OPEN);
    CHECK(mapped_read("", count_read, &calls) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_read(path, NULL, &calls) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(calls == 1);
    CHECK(remove(path) == 0);

    make_file(path, sizeof(path), 1, 21);
#if !defined(_WIN32)
    CHECK(chmod(path, 0444) == 0);
#endif
    char alias[84];
    const int length = snprintf(alias, sizeof(alias), "./%s", path);
    CHECK(length > 0 && (size_t)length < sizeof(alias));
    event proceed;
    event_init(&proceed);
    read_job job, alias_job;
    start_job(&job, path, 21, &proceed, false);
    CHECK(event_wait(&job.entered, timeout_ms));
    start_job(&alias_job, alias, 21, &proceed, false);
    CHECK(event_wait(&alias_job.entered, timeout_ms));
    CHECK(job.view == alias_job.view);
    event_set(&proceed);
    finish_job(&job, 37);
    finish_job(&alias_job, 37);
    event_destroy(&proceed);
    CHECK(remove(path) == 0);
}

#if defined(_WIN32)
static int win_lock_process(const char *path, const char *ready, const char *release, bool exclusive)
{
    HANDLE ready_event = OpenEventA(EVENT_MODIFY_STATE, FALSE, ready);
    HANDLE release_event = OpenEventA(SYNCHRONIZE, FALSE, release);
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, 0, NULL);
    CHECK(ready_event && release_event && file != INVALID_HANDLE_VALUE);
    OVERLAPPED lock = {0};
    CHECK(LockFileEx(file, exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0, 0, MAXDWORD, MAXDWORD, &lock));
    event_set(&ready_event);
    CHECK(event_wait(&release_event, timeout_ms));
    CHECK(UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &lock));
    CHECK(CloseHandle(file));
    event_destroy(&ready_event);
    event_destroy(&release_event);
    return 0;
}

static void test_contention(bool writing)
{
    char path[80], other_path[80];
    make_file(path, sizeof(path), 0, 13);
    make_file(other_path, sizeof(other_path), 1, 3);
    char ready_name[80], release_name[80], executable[MAX_PATH], command[MAX_PATH * 2];
    CHECK(snprintf(ready_name, sizeof(ready_name), "Local\\mapped-test-ready-%u", process_id()) > 0);
    CHECK(snprintf(release_name, sizeof(release_name), "Local\\mapped-test-release-%u", process_id()) > 0);
    HANDLE ready = CreateEventA(NULL, TRUE, FALSE, ready_name);
    HANDLE release = CreateEventA(NULL, TRUE, FALSE, release_name);
    CHECK(ready && release);
    CHECK(GetModuleFileNameA(NULL, executable, sizeof(executable)) < sizeof(executable));
    const int count = snprintf(command, sizeof(command), "\"%s\" %s %s %s %s",
                               executable, writing ? "shared-lock-child" : "exclusive-lock-child",
                               path, ready_name, release_name);
    CHECK(count > 0 && (size_t)count < sizeof(command));
    STARTUPINFOA startup = {0};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process;
    CHECK(CreateProcessA(executable, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));

    CHECK(event_wait(&ready, timeout_ms));
    read_job reader;
    write_job writer;
    if (writing) {
        start_writer(&writer, path);
        CHECK(!event_wait(&writer.finished, quiet_ms));
    } else {
        start_job(&reader, path, 13, NULL, false);
        CHECK(!event_wait(&reader.entered, quiet_ms));
    }
    int calls = 0;
    CHECK(mapped_read(other_path, count_read, &calls) == 37 && calls == 1);
    event_set(&release);
    if (writing) {
        finish_writer(&writer);
    } else {
        finish_job(&reader, 37);
    }
    CHECK(WaitForSingleObject(process.hProcess, timeout_ms) == WAIT_OBJECT_0);
    DWORD child_status;
    CHECK(GetExitCodeProcess(process.hProcess, &child_status) && child_status == 0);
    CHECK(CloseHandle(process.hThread));
    CHECK(CloseHandle(process.hProcess));
    event_destroy(&ready);
    event_destroy(&release);
    CHECK(remove(path) == 0 && remove(other_path) == 0);
}
#else
static void test_contention(bool writing)
{
    char path[80], other_path[80];
    make_file(path, sizeof(path), 0, 13);
    make_file(other_path, sizeof(other_path), 1, 3);
    int ready[2], release[2];
    CHECK(pipe(ready) == 0 && pipe(release) == 0);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(ready[0]);
        close(release[1]);
#if defined(F_OFD_SETLK)
        const int file = open(path, O_RDWR);
        struct flock lock = {0};
        lock.l_type = writing ? F_RDLCK : F_WRLCK;
        lock.l_whence = SEEK_SET;
        if (file < 0 || fcntl(file, F_OFD_SETLK, &lock) != 0) {
            _exit(1);
        }
        char byte;
        if (write(ready[1], "R", 1) != 1 || read(release[0], &byte, 1) != 1) {
            _exit(2);
        }
        _exit(close(file) != 0);
#else
        _exit(1);
#endif
    }
    close(ready[1]);
    close(release[0]);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1);
    read_job reader;
    write_job writer;
    if (writing) {
        start_writer(&writer, path);
        CHECK(!event_wait(&writer.finished, quiet_ms));
    } else {
        start_job(&reader, path, 13, NULL, false);
        CHECK(!event_wait(&reader.entered, quiet_ms));
    }
    int calls = 0;
    CHECK(mapped_read(other_path, count_read, &calls) == 37 && calls == 1);
    CHECK(write(release[1], "R", 1) == 1);
    if (writing) {
        finish_writer(&writer);
    } else {
        finish_job(&reader, 37);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(ready[0]);
    close(release[1]);
    CHECK(remove(path) == 0 && remove(other_path) == 0);
}

static void truncate_then_exit(int file, size_t size)
{
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        _exit(ftruncate(file, (off_t)size) != 0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

static void test_read_contention(void) { test_contention(false); }
static void test_write_contention(void) { test_contention(true); }

static size_t mapping_page_size(void)
{
#if defined(_WIN32)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const size_t page = info.dwPageSize;
#elif defined(__APPLE__)
    const size_t page = vm_kernel_page_size;
#else
    const long page_size = sysconf(_SC_PAGESIZE);
    CHECK(page_size > 0);
    const size_t page = (size_t)page_size;
#endif
    return page;
}

static void test_recovery(void)
{
    const size_t page = mapping_page_size();
    char path[80];
    make_file(path, sizeof(path), 0, 3 * page);
    event start_fault, finish_old;
    event_init(&start_fault);
    event_init(&finish_old);
    read_job faulting, old, replacement;
    start_job(&faulting, path, 3 * page, &start_fault, true);
    CHECK(event_wait(&faulting.entered, timeout_ms));
    start_job(&old, path, 3 * page, &finish_old, false);
    CHECK(event_wait(&old.entered, timeout_ms));

    size_t expected = 3 * page;
#if !defined(_WIN32)
    const int file = open(path, O_RDWR);
    CHECK(file >= 0);
    truncate_then_exit(file, page);
    CHECK(close(file) == 0);
    expected = page;
#endif
    event_set(&start_fault);
    finish_job(&faulting, MAPPED_ERR_MAPPING_FAULT);
    start_job(&replacement, path, expected, NULL, false);
    CHECK(!event_wait(&replacement.entered, quiet_ms));
    CHECK(!event_wait(&replacement.finished, 0));
    event_set(&finish_old);
    finish_job(&old, MAPPED_ERR_VIEW_INVALIDATED);
    finish_job(&replacement, 37);

#if defined(_WIN32)
    const HANDLE file = CreateFileA(path, GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                    OPEN_EXISTING, 0, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    LARGE_INTEGER size;
    size.QuadPart = (LONGLONG)page;
    CHECK(SetFilePointerEx(file, size, NULL, FILE_BEGIN) && SetEndOfFile(file));
    CHECK(CloseHandle(file));
    read_job shortened;
    start_job(&shortened, path, page, NULL, false);
    finish_job(&shortened, 37);
#endif
    event_destroy(&start_fault);
    event_destroy(&finish_old);
    CHECK(remove(path) == 0);
}

static void test_capacity(void)
{
    enum { capacity = 10 };
    char paths[capacity + 1][80];
    read_job jobs[capacity];
    event proceed;
    event_init(&proceed);
    for (unsigned index = 0; index <= capacity; ++index) {
        make_file(paths[index], sizeof(paths[index]), index, 13);
    }
    for (unsigned index = 0; index < capacity; ++index) {
        start_job(&jobs[index], paths[index], 13, &proceed, false);
        CHECK(event_wait(&jobs[index].entered, timeout_ms));
    }
    int calls = 0;
    CHECK(mapped_read(paths[0], count_read, &calls) == 37 && calls == 1);
    CHECK(mapped_read(paths[capacity], count_read, &calls) == MAPPED_ERR_CAPACITY && calls == 1);

    event_set(&proceed);
    for (unsigned index = 0; index < capacity; ++index) {
        finish_job(&jobs[index], 37);
    }
    CHECK(mapped_read(paths[capacity], count_read, &calls) == 37 && calls == 2);
    for (unsigned index = 0; index <= capacity; ++index) {
        CHECK(remove(paths[index]) == 0);
    }
    event_destroy(&proceed);
}

typedef struct {
    const uint8_t *data;
    size_t size;
} expected_view;

static int compare_view(const uint8_t *data, size_t size, void *opaque)
{
    const expected_view *expected = opaque;
    CHECK(size == expected->size);
    if (size != 0) {
        CHECK(memcmp(data, expected->data, size) == 0);
    } else {
        CHECK(data == NULL);
    }
    return MAPPED_OK;
}

static void check_view(const char *path, const uint8_t *data, size_t size)
{
    expected_view expected = {data, size};
    CHECK(mapped_read(path, compare_view, &expected) == MAPPED_OK);
}

static void test_write_edits(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 0);
    check_view(path, NULL, 0);
    enum { payload_size = 3 * 65536 + 73, gap = 11, insert_offset = 37, erase_size = 70001 };
    static uint8_t payload[payload_size];
    static uint8_t expected[gap + payload_size + 8];
    for (size_t index = 0; index < sizeof(payload); ++index) {
        payload[index] = (uint8_t)(index % 251);
    }
    size_t size = gap + payload_size;
    memcpy(expected + gap, payload, sizeof(payload));
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(gap, payload, sizeof(payload)) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, expected, size);

    const uint8_t patch[] = {255, 254, 253, 252, 251};
    memcpy(expected + 17, patch, sizeof(patch));
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(17, patch, sizeof(patch)) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, expected, size);

    memmove(expected + insert_offset + sizeof(patch), expected + insert_offset, size - insert_offset);
    memcpy(expected + insert_offset, patch, sizeof(patch));
    size += sizeof(patch);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_insert(insert_offset, patch, sizeof(patch)) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, expected, size);

    memmove(expected + 7, expected + 7 + erase_size, size - 7 - erase_size);
    size -= erase_size;
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_erase(7, erase_size) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, expected, size);

    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_insert((int64_t)size + 1, patch, sizeof(patch)) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_erase((int64_t)size - 1, 2) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(INT64_MAX, patch, sizeof(patch)) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(-1, patch, sizeof(patch)) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(0, NULL, 1) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_erase(0, 0) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, expected, size);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_erase(0, size) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, NULL, 0);
    CHECK(remove(path) == 0);
}

static void test_atomic_write(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    enum { distant_offset = 131075, final_size = 131076 };
    static uint8_t expected[final_size];
    memset(expected, 'R', 13);
    check_view(path, expected, 13);

    const uint8_t patch[] = {'X', 'Y'};
    CHECK(mapped_atomic_write(path, 1, patch, sizeof(patch)) == MAPPED_OK);
    memcpy(expected + 1, patch, sizeof(patch));
    CHECK(mapped_atomic_write(path, 3, patch, sizeof(patch)) == MAPPED_OK);
    memcpy(expected + 3, patch, sizeof(patch));
    CHECK(mapped_atomic_write(path, 7, patch, sizeof(patch)) == MAPPED_ERR_INVALID_ARGUMENT);
    check_view(path, expected, 13);

    CHECK(mapped_atomic_write(path, 14, patch, sizeof(patch)) == MAPPED_OK);
    memcpy(expected + 14, patch, sizeof(patch));
    check_view(path, expected, 16);
    CHECK(mapped_atomic_write(path, distant_offset, patch, 1) == MAPPED_OK);
    expected[distant_offset] = patch[0];
    check_view(path, expected, final_size);
    CHECK(remove(path) == 0);
}

static void test_writer_admission_with_alias(bool hard_link)
{
    char path[80], alias[84], other_path[80];
    make_file(path, sizeof(path), 0, 13);
    make_file(other_path, sizeof(other_path), 1, 1);
    const int length = snprintf(alias, sizeof(alias), hard_link ? "%s-ln" : "./%s", path);
    CHECK(length > 0 && (size_t)length < sizeof(alias));
    if (hard_link) {
#if defined(_WIN32)
        CHECK(CreateHardLinkA(alias, path, NULL));
#else
        const int status = link(path, alias);
#if defined(__ANDROID__)
        if (status != 0 && (errno == EACCES || errno == EPERM)) {
            CHECK(remove(other_path) == 0 && remove(path) == 0);
            puts("The Android test host denied hard-link creation");
            exit(77);
        }
#endif
        CHECK(status == 0);
#endif
    }
    event proceed;
    event_init(&proceed);
    read_job active, late;
    write_job writer;
    start_job(&active, path, 13, &proceed, false);
    CHECK(event_wait(&active.entered, timeout_ms));
    start_writer(&writer, alias);
    CHECK(!event_wait(&writer.finished, quiet_ms));
    start_job(&late, path, 14, NULL, false);
    CHECK(!event_wait(&late.entered, quiet_ms));

    CHECK(mapped_write_begin(other_path) == MAPPED_OK);
    CHECK(mapped_write(0, (const uint8_t *)"S", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(other_path, (const uint8_t *)"S", 1);
    event_set(&proceed);
    finish_job(&active, 37);
    finish_writer(&writer);
    finish_job(&late, 37);

    event_destroy(&proceed);
    if (hard_link) {
        CHECK(remove(alias) == 0);
    }
    CHECK(remove(other_path) == 0 && remove(path) == 0);
}

static void test_writer_admission(void) { test_writer_admission_with_alias(false); }
static void test_hard_link_alias(void) { test_writer_admission_with_alias(true); }

#if defined(MAPPED_FILE_IO_TEST_WRITE_FAULT)
static bool inject_write_fault;

void mapped_test_before_write_copy(const uint8_t *destination)
{
    if (inject_write_fault) {
        inject_write_fault = false;
        ULONG_PTR parameters[] = {1, (ULONG_PTR)destination, ERROR_WRITE_FAULT};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, parameters);
        CHECK(false);
    }
}

static void test_write_mapping_fault(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 3);
    HANDLE probe = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, 0, NULL);
    CHECK(probe != INVALID_HANDLE_VALUE);

    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(0, (const uint8_t *)"X", 1) == MAPPED_OK);
    inject_write_fault = true;
    CHECK(mapped_write(1, (const uint8_t *)"Y", 1) == MAPPED_ERR_WRITE_INCOMPLETE);
    CHECK(!inject_write_fault);
    CHECK(mapped_write(2, (const uint8_t *)"Z", 1) == MAPPED_ERR_WRITE_INCOMPLETE);

    const DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY;
    OVERLAPPED lock = {0};
    CHECK(!LockFileEx(probe, flags, 0, MAXDWORD, MAXDWORD, &lock));
    CHECK(GetLastError() == ERROR_LOCK_VIOLATION);
    CHECK(mapped_write_end() == MAPPED_ERR_WRITE_INCOMPLETE);
    CHECK(mapped_write_end() == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(LockFileEx(probe, flags, 0, MAXDWORD, MAXDWORD, &lock));
    CHECK(UnlockFileEx(probe, 0, MAXDWORD, MAXDWORD, &lock));
    CHECK(CloseHandle(probe));

    check_view(path, (const uint8_t *)"XRR", 3);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(2, (const uint8_t *)"Z", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, (const uint8_t *)"XRZ", 3);
    CHECK(remove(path) == 0);
}
#endif

static void test_write_path_changed(void)
{
    char path[80], replacement[80], moved[88];
    make_file(path, sizeof(path), 0, 3);
    make_file(replacement, sizeof(replacement), 1, 4);
    const int length = snprintf(moved, sizeof(moved), "%s-moved", path);
    CHECK(length > 0 && (size_t)length < sizeof(moved));

    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(rename(path, moved) == 0);
    CHECK(rename(replacement, path) == 0);
    CHECK(mapped_write(0, (const uint8_t *)"X", 1) == MAPPED_ERR_FILE_CHANGED);
    CHECK(mapped_write_end() == MAPPED_ERR_FILE_CHANGED);
    check_view(moved, (const uint8_t *)"RRR", 3);
    check_view(path, (const uint8_t *)"RRRR", 4);
    CHECK(remove(moved) == 0);

    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_insert(4, (const uint8_t *)"X", 1) == MAPPED_OK);
    CHECK(rename(path, moved) == 0);
    CHECK(mapped_erase(0, 1) == MAPPED_ERR_FILE_CHANGED);
    CHECK(rename(moved, path) == 0);
    CHECK(mapped_insert(0, (const uint8_t *)"Y", 1) == MAPPED_ERR_FILE_CHANGED);
    CHECK(mapped_write_end() == MAPPED_ERR_FILE_CHANGED);
    check_view(path, (const uint8_t *)"RRRRX", 5);

    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(0, (const uint8_t *)"Y", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    check_view(path, (const uint8_t *)"YRRRX", 5);
    CHECK(remove(path) == 0);
}

static void test_edit_scope(void)
{
    char path[80], alias[84], other_path[80];
    make_file(path, sizeof(path), 0, 3);
    make_file(other_path, sizeof(other_path), 1, 1);
    check_view(path, (const uint8_t *)"RRR", 3);
    const int length = snprintf(alias, sizeof(alias), "./%s", path);
    CHECK(length > 0 && (size_t)length < sizeof(alias));

    CHECK(mapped_write(0, (const uint8_t *)"X", 1) == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_insert(0, (const uint8_t *)"X", 1) == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_erase(0, 1) == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_write_end() == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_write_begin(".") == MAPPED_ERR_OPEN);
    CHECK(mapped_write_end() == MAPPED_ERR_NO_WRITE_SESSION);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write_begin(alias) == MAPPED_ERR_REENTRANT);
    CHECK(mapped_atomic_write(alias, 0, (const uint8_t *)"X", 1) == MAPPED_ERR_REENTRANT);
    int calls = 0;
    CHECK(mapped_read(alias, count_read, &calls) == MAPPED_ERR_REENTRANT && calls == 0);

    write_job other;
    start_writer(&other, other_path);
    finish_writer(&other);

    /* Each edit sees the length and offsets left by the preceding edit. */
    CHECK(mapped_write(1, (const uint8_t *)"X", 1) == MAPPED_OK);
    CHECK(mapped_insert(0, (const uint8_t *)"R", 1) == MAPPED_OK);
    CHECK(mapped_write(4, (const uint8_t *)"AB", 2) == MAPPED_OK);
    CHECK(mapped_write(3, (const uint8_t *)"Y", 1) == MAPPED_OK);
    CHECK(mapped_erase(1, 1) == MAPPED_OK);
    CHECK(mapped_write(3, (const uint8_t *)"C", 1) == MAPPED_OK);

    read_job reader;
    start_job(&reader, alias, 5, NULL, false);
    CHECK(!event_wait(&reader.entered, quiet_ms));
    CHECK(mapped_write_end() == MAPPED_OK);
    finish_job(&reader, 37);
    check_view(path, (const uint8_t *)"RXYCB", 5);
    check_view(other_path, (const uint8_t *)"RR", 2);
    CHECK(mapped_write_end() == MAPPED_ERR_NO_WRITE_SESSION);

    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(0, (const uint8_t *)"Z", 1) == MAPPED_OK);
    CHECK(mapped_erase(5, 1) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_insert(0, (const uint8_t *)"Z", 1) == MAPPED_ERR_INVALID_ARGUMENT);
    CHECK(mapped_write_end() == MAPPED_ERR_INVALID_ARGUMENT);
    check_view(path, (const uint8_t *)"ZXYCB", 5);
    CHECK(remove(path) == 0 && remove(other_path) == 0);
}

#include "boundaries.h"

#if !defined(_WIN32)
static void test_blocked_signal(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    sigset_t mask, old;
    CHECK(sigemptyset(&mask) == 0 && sigaddset(&mask, SIGBUS) == 0);
    CHECK(pthread_sigmask(SIG_BLOCK, &mask, &old) == 0);
    int calls = 0;
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_PROTECTION && calls == 0);
    CHECK(pthread_sigmask(SIG_SETMASK, &old, NULL) == 0);
    CHECK(mapped_read(path, count_read, &calls) == 37 && calls == 1);
    CHECK(remove(path) == 0);
}

static void application_sigbus(int signal_number, siginfo_t *info, void *context)
{
    (void)signal_number;
    (void)info;
    (void)context;
    _exit(1);
}

static void test_claimed_signal(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    struct sigaction action = {0}, after;
    action.sa_sigaction = application_sigbus;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGBUS, &action, NULL) == 0);
    int calls = 0;
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_PROTECTION && calls == 0);
    CHECK(sigaction(SIGBUS, NULL, &after) == 0 && after.sa_sigaction == application_sigbus);
    CHECK(remove(path) == 0);
}

static int unrelated_signal(const uint8_t *data, size_t size, void *opaque)
{
    (void)data;
    (void)size;
    (void)opaque;
    raise(SIGBUS);
    return MAPPED_OK;
}

static void test_unrelated_signal(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        const struct rlimit limit = {0, 0};
        setrlimit(RLIMIT_CORE, &limit);
        (void)mapped_read(path, unrelated_signal, NULL);
        _exit(1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    CHECK(remove(path) == 0);
}

static int touch_unrelated_mapping(const uint8_t *data, size_t size, void *opaque)
{
    (void)data;
    (void)size;
    const uint8_t byte = *(const volatile uint8_t *)opaque;
    (void)byte;
    return MAPPED_OK;
}

static void test_kernel_fault_filter(bool wrong_thread)
{
    char path[80], outside[80];
    const size_t page = mapping_page_size();
    make_file(path, sizeof(path), 0, page);
    make_file(outside, sizeof(outside), 1, page);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        const struct rlimit limit = {0, 0};
        CHECK(setrlimit(RLIMIT_CORE, &limit) == 0);
        if (wrong_thread) {
            event hold;
            event_init(&hold);
            read_job worker;
            start_job(&worker, path, page, &hold, false);
            CHECK(event_wait(&worker.entered, timeout_ms));
            const int file = open(path, O_RDWR);
            CHECK(file >= 0 && ftruncate(file, 0) == 0);
            (void)touch_unrelated_mapping(NULL, 0, (void *)worker.view);
        } else {
            const int file = open(outside, O_RDWR);
            CHECK(file >= 0);
            void *mapping = mmap(NULL, page, PROT_READ, MAP_SHARED, file, 0);
            CHECK(mapping != MAP_FAILED && ftruncate(file, 0) == 0);
            (void)mapped_read(path, touch_unrelated_mapping, mapping);
        }
        _exit(1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    CHECK(remove(outside) == 0 && remove(path) == 0);
}

static void test_outside_mapping(void) { test_kernel_fault_filter(false); }
static void test_wrong_fault_thread(void) { test_kernel_fault_filter(true); }

static void test_shrink_without_fault(void)
{
    char path[80];
    const size_t page = mapping_page_size();
    make_file(path, sizeof(path), 0, 2 * page);
    read_job before, after;
    start_job(&before, path, 2 * page, NULL, false);
    finish_job(&before, 37);
    const int file = open(path, O_RDWR);
    CHECK(file >= 0 && ftruncate(file, (off_t)page) == 0 && close(file) == 0);
    start_job(&after, path, 2 * page, NULL, false);
    finish_job(&after, 37);
    CHECK(before.view == after.view);
    CHECK(remove(path) == 0);
}

static void test_checkpoints(void)
{
    enum { capacity = 32 };
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    read_job jobs[capacity];
    event proceed;
    event_init(&proceed);
    for (unsigned index = 0; index < capacity; ++index) {
        start_job(&jobs[index], path, 13, &proceed, false);
    }
    for (unsigned index = 0; index < capacity; ++index) {
        CHECK(event_wait(&jobs[index].entered, timeout_ms));
    }
    int calls = 0;
    CHECK(mapped_read(path, count_read, &calls) == MAPPED_ERR_PROTECTION && calls == 0);
    event_set(&proceed);
    for (unsigned index = 0; index < capacity; ++index) {
        finish_job(&jobs[index], 37);
    }
    CHECK(mapped_read(path, count_read, &calls) == 37 && calls == 1);
    event_destroy(&proceed);
    CHECK(remove(path) == 0);
}

static void test_partial_write(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 1);
    static uint8_t expected[512];
    expected[0] = 'R';

    const struct rlimit limited = {sizeof(expected), 0};
    struct rlimit saved_limit;
    CHECK(getrlimit(RLIMIT_FSIZE, &saved_limit) == 0);
    struct rlimit applied = limited;
    applied.rlim_max = saved_limit.rlim_max;
    CHECK(setrlimit(RLIMIT_FSIZE, &applied) == 0);
    struct sigaction ignored = {0}, previous;
    ignored.sa_handler = SIG_IGN;
    CHECK(sigemptyset(&ignored.sa_mask) == 0 && sigaction(SIGXFSZ, &ignored, &previous) == 0);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(sizeof(expected), (const uint8_t *)"WXYZ", 4) == MAPPED_ERR_IO);
    CHECK(mapped_write_end() == MAPPED_ERR_IO);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(sizeof(expected) - 2, (const uint8_t *)"WXYZ", 4) ==
          MAPPED_ERR_WRITE_INCOMPLETE);
    CHECK(mapped_write_end() == MAPPED_ERR_WRITE_INCOMPLETE);
    CHECK(sigaction(SIGXFSZ, &previous, NULL) == 0 && setrlimit(RLIMIT_FSIZE, &saved_limit) == 0);

    expected[sizeof(expected) - 2] = 'W';
    expected[sizeof(expected) - 1] = 'X';
    check_view(path, expected, sizeof(expected));

    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(0, (const uint8_t *)"Y", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    expected[0] = 'Y';
    check_view(path, expected, sizeof(expected));
    CHECK(remove(path) == 0);
}
#endif

#if defined(MAPPED_FILE_IO_TEST_HOOKS)
#include "read_injected.h"
#endif

int main(int argc, char **argv)
{
#if defined(_WIN32)
    if (argc == 5 && (strcmp(argv[1], "shared-lock-child") == 0 ||
                      strcmp(argv[1], "exclusive-lock-child") == 0)) {
        return win_lock_process(argv[2], argv[3], argv[4], strcmp(argv[1], "exclusive-lock-child") == 0);
    }
#endif
    CHECK(argc == 2);
    const struct {
        const char *name;
        void (*run)(void);
    } tests[] = {
        {"basic", test_basic},
        {"contention", test_read_contention},
        {"recovery", test_recovery},
        {"capacity", test_capacity},
        {"write_edits", test_write_edits},
        {"write_atomic", test_atomic_write},
        {"write_admission", test_writer_admission},
        {"write_hard_link", test_hard_link_alias},
        {"write_contention", test_write_contention},
        {"write_scope", test_edit_scope},
        {"write_path_changed", test_write_path_changed},
        {"write_atomic_publication", test_atomic_publication},
        {"write_boundaries", test_write_boundaries},
#if defined(_WIN32) && defined(MAPPED_FILE_IO_TEST_HOOKS)
        {"exception_type", test_wrong_exception_type},
        {"exception_address", test_wrong_exception_address},
        {"exception_parameters", test_wrong_exception_parameters},
#endif
#if defined(MAPPED_FILE_IO_TEST_HOOKS)
        {"recovery_race", test_recovery_race},
        {"recovery_full", test_recovery_full},
        {"mapping_errors", test_mapping_errors},
        {"unmap_failure", test_retired_view_unmap_failure},
        {"eviction_order", test_eviction_order},
        {"lock_lifetime", test_lock_lifetime},
        {"lock_failures", test_lock_failures},
        {"edit_failures", test_edit_failures},
        {"atomic_fault", test_injected_atomic_fault},
#if defined(_WIN32)
        {"write_view_fallback", test_write_view_fallback},
#endif
#endif
#if defined(MAPPED_FILE_IO_TEST_WRITE_FAULT)
        {"write_mapping_fault", test_write_mapping_fault},
#endif
#if !defined(_WIN32)
        {"blocked_signal", test_blocked_signal},
        {"claimed_signal", test_claimed_signal},
        {"unrelated_signal", test_unrelated_signal},
        {"outside_mapping", test_outside_mapping},
        {"wrong_fault_thread", test_wrong_fault_thread},
        {"shrink_without_fault", test_shrink_without_fault},
        {"checkpoints", test_checkpoints},
        {"write_partial", test_partial_write},
#endif
    };
    for (size_t index = 0; index < sizeof(tests) / sizeof(tests[0]); ++index) {
        if (strcmp(tests[index].name, argv[1]) == 0) {
            tests[index].run();
            printf("PASS %s\n", argv[1]);
            return 0;
        }
    }
    return 1;
}
