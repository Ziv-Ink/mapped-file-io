#include "mapped_file_io.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#include <share.h>
#define PID GetCurrentProcessId()
#define OPEN(p, m) _fsopen(p, m, _SH_DENYNO)
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <pthread.h>
#include <unistd.h>
#define PID getpid()
#define OPEN(p, m) fopen(p, m)
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s (errno=%d)\n", __LINE__, #x, errno); exit(1); } } while (0)
#define OK(x) do { mapped_file_status rc_ = (x); if (rc_) { fprintf(stderr, "line %d: %s status=%d errno=%d\n", __LINE__, #x, (int)rc_, errno); exit(1); } } while (0)
static char path[96], backup[104], other[104];
static mapped_file *file;
static mapped_read_batch reads = {0};
static mapped_edit_batch edits = {0};
static unsigned threads;
static atomic_uint calls;
static uint8_t output[64];

static void seed(const char *name, const char *bytes)
{
    FILE *fp = OPEN(name, "wb");
    CHECK(fp && fwrite(bytes, 1, strlen(bytes), fp) == strlen(bytes) && !fclose(fp));
}

static void expect(const char *name, const char *bytes)
{
    FILE *fp = OPEN(name, "rb");
    if (!bytes) { CHECK(!fp && errno == ENOENT); return; }
    char data[128];
    CHECK(fp && fread(data, 1, sizeof data, fp) == strlen(bytes));
    CHECK(!memcmp(data, bytes, strlen(bytes)) && !fclose(fp));
}

static mapped_file_status read_byte(const uint8_t *p, size_t n, size_t i, uint8_t *out)
{
    if (!n) {
        CHECK(!p);
        return MAPPED_FILE_OK;
    }
    *out = p[i % n];
    atomic_fetch_add(&calls, 1);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(read_byte, (size_t, i), (uint8_t *, out));

static mapped_file_status zero(const uint8_t *p, size_t n)
{
    CHECK(p && n && mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_NESTED);
    mapped_read_batch r = {0};
    mapped_edit_batch e = {0};
    CHECK(mapped_read_batch_reserve(&r, 1, 0) == MAPPED_FILE_NESTED);
    mapped_read_batch_clear(&r);
    CHECK(mapped_read_batch_add_raw(&r, nullptr, nullptr, 0) == MAPPED_FILE_NESTED);
    CHECK(mapped_edit_batch_add_erase(&e, 0, 1) == MAPPED_FILE_NESTED);
    CHECK(mapped_file_executor_set_single_instance() == MAPPED_FILE_NESTED);
    mapped_read_batch_free(&r);
    mapped_edit_batch_free(&e);
    CHECK(mapped_file_refresh(file) == MAPPED_FILE_NESTED);
    CHECK(mapped_file_executor_shutdown() == MAPPED_FILE_NESTED);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(zero);

static mapped_file_status reject(const uint8_t *p, size_t n)
{
    CHECK(n && p[0]);
#ifdef _WIN32
    SetLastError(123);
#else
    errno = 123;
#endif
    return MAPPED_FILE_IO_ERROR;
}
MAPPED_READ_DEFINE_CALLBACK(reject);

static void queue_bytes(size_t count)
{
    mapped_read_batch_clear(&reads);
    calls = 0;
    memset(output, 0, sizeof output);
    size_t i = 0;
    for (size_t j = 0; j < count; ++j)
        OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_byte, i++, &output[j]));
    CHECK(i == count);
}

static mapped_file_status read_marker(const uint8_t *data, size_t size, uint8_t marker)
{
    CHECK(size == 8 && data[0] == marker);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(read_marker, (uint8_t, marker));

static mapped_file_status read_raw(const uint8_t *data, size_t size, const void *args)
{
    uint64_t value;
    CHECK(args);
    memcpy(&value, args, sizeof value);
    CHECK(size == 8 && data[0] == 'A' && value == UINT64_MAX);
    ++calls;
    return MAPPED_FILE_OK;
}

static void api(void)
{
    mapped_read_batch batch = {0};
    CHECK(mapped_read_batch_size(&batch) == 0);
    CHECK(mapped_read_batch_reserve(nullptr, 1, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    OK(mapped_read_batch_reserve(&batch, 0, 0));
    CHECK(!batch.private_arena);
    CHECK(mapped_read_batch_reserve(&batch, SIZE_MAX, 0) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_read_batch_reserve(&batch, 1, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_read_batch_clear(&batch);
    CHECK(mapped_read_batch_reserve(&batch, 1, SIZE_MAX) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_INVALID_ARGUMENT);
    uint64_t value = UINT64_MAX;
    OK(mapped_read_batch_add_raw(&batch, read_raw, &value, sizeof value));
    CHECK(mapped_read_batch_add_raw(&batch, read_raw, &value, SIZE_MAX) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, zero) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_read_batch_size(&batch) == 1);
    calls = 0;
    CHECK(mapped_file_execute_read_batch(file, &batch, 0, threads) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!batch.private_arena && !batch.private_status && !calls);
    // A single byte puts both the raw integer and the typed pointer record
    // off their natural alignment. Both callbacks must still see copied values.
    uint8_t result = 0;
    OK(mapped_read_batch_reserve(&batch, 102, 1 + 100 * sizeof value + sizeof(mapped_read_args_read_byte)));
    CHECK(!mapped_read_batch_size(&batch));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, read_marker, 'A'));
    for (size_t i = 0; i < 100; ++i)
        OK(mapped_read_batch_add_raw(&batch, read_raw, &value, sizeof value));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, read_byte, 0, &result));
    CHECK(mapped_read_batch_size(&batch) == 102);
    value = 0;
    OK(mapped_file_execute_read_batch(file, &batch, 0, threads));
    CHECK(!batch.private_arena && !batch.private_status && calls == 101 && result == 'A');

    OK(mapped_read_batch_reserve(&batch, 1, 0));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, zero));
    struct mapped_batch_arena *arena = batch.private_arena;
    mapped_read_batch_clear(&batch);
    CHECK(batch.private_arena == arena && !mapped_read_batch_size(&batch));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, zero));
    CHECK(batch.private_arena == arena);
    OK(mapped_file_execute_read_batch(file, &batch, 0, threads));
    CHECK(!batch.private_arena && !batch.private_status);
    mapped_read_batch_free(&batch);
    mapped_read_batch_free(nullptr);
    mapped_edit_batch_free(nullptr);
    mapped_file_close(nullptr, true);
    OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
    OK(mapped_file_execute_edit_batch(file, &edits));
    OK(mapped_file_execute_atomic_overwrite(file, UINT64_MAX, nullptr, 0));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, zero));
    CHECK(mapped_file_execute_read_batch(file, &reads, 0, 0) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!reads.private_arena && !reads.private_status);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, zero));
    OK(mapped_file_execute_read_batch(file, &reads, 0, SIZE_MAX));
    CHECK(!reads.private_arena && !reads.private_status);
}

static void reusable(void)
{
    mapped_read_batch r = {.reuse = true};
    mapped_edit_batch e = {.reuse = true};
    OK(mapped_file_execute_read_batch(file, &r, 0, threads));
    OK(mapped_file_execute_edit_batch(file, &e));
    CHECK(r.reuse && e.reuse && !r.private_arena && !e.private_arena);
    OK(mapped_edit_batch_reserve(&e, 8, 8));
    OK(mapped_read_batch_reserve(&r, sizeof output, sizeof output * sizeof(mapped_read_args_read_byte)));
    struct mapped_batch_arena *writing = e.private_arena;
    struct mapped_batch_arena *reading = r.private_arena;
    for (unsigned round = 0; round < 3; ++round) {
        char bytes[] = "abcdefgh";
        bytes[0] = (char)('a' + round);
        for (size_t i = 0; i < 8; ++i) {
            char value = bytes[i];
            OK(mapped_edit_batch_add_overwrite(&e, i, &value, 1));
        }
        OK(mapped_file_execute_edit_batch(file, &e));
        CHECK(e.reuse && e.private_arena == writing && !mapped_edit_batch_size(&e));
        calls = 0;
        for (size_t i = 0; i < sizeof output; ++i)
            OK(MAPPED_READ_BATCH_ADD_CALLBACK(&r, read_byte, i, &output[i]));
        OK(mapped_file_execute_read_batch(file, &r, 0, threads));
        CHECK(r.reuse && r.private_arena == reading && !mapped_read_batch_size(&r));
        CHECK(calls == sizeof output);
        for (size_t i = 0; i < sizeof output; ++i) CHECK(output[i] == (uint8_t)bytes[i % 8]);
    }

    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&r, reject));
    CHECK(mapped_file_execute_read_batch(file, &r, 0, threads) == MAPPED_FILE_IO_ERROR);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&r, reject));
    CHECK(mapped_file_execute_read_batch(file, &r, 0, 0) == MAPPED_FILE_INVALID_ARGUMENT);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&r, reject));
    CHECK(mapped_read_batch_add_raw(&r, nullptr, nullptr, 0) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_read_batch(file, &r, 0, threads) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(r.private_arena == reading && !r.private_status && !mapped_read_batch_size(&r));

    OK(mapped_edit_batch_add_erase(&e, 0, 1));
    CHECK(mapped_edit_batch_add_insert(&e, 1, nullptr, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_edit_batch(file, &e) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(e.private_arena == writing && !e.private_status && !mapped_edit_batch_size(&e));
    OK(mapped_edit_batch_add_insert(&e, 0, "X", 1));
    OK(mapped_edit_batch_add_erase(&e, 0, 1));
    OK(mapped_file_execute_edit_batch(file, &e));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&r, read_byte, 0, output));
    OK(mapped_file_execute_read_batch(file, &r, 0, threads));
    CHECK(output[0] == 'X');
    expect(path, "Xbcdefgh");
    CHECK(r.private_arena == reading && e.private_arena == writing);
    mapped_read_batch_free(&r);
    mapped_edit_batch_free(&e);
    CHECK(!r.private_arena && !e.private_arena && !r.reuse && !e.reuse);
    mapped_read_batch_free(&r);
    mapped_edit_batch_free(&e);
}

static void invalid_inputs(void)
{
    mapped_file *candidate = file;
    CHECK(mapped_file_open(nullptr, path, "mfio-unused.bak") == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_open(&candidate, nullptr, "mfio-unused.bak") == MAPPED_FILE_INVALID_ARGUMENT && !candidate);
    CHECK(mapped_file_open(&candidate, "", "mfio-unused.bak") == MAPPED_FILE_INVALID_ARGUMENT && !candidate);
    CHECK(mapped_file_open(&candidate, path, "") == MAPPED_FILE_INVALID_ARGUMENT && !candidate);
    CHECK(mapped_file_open(&candidate, other, "mfio-unused.bak") == MAPPED_FILE_IO_ERROR && !candidate);
    CHECK(mapped_file_refresh(nullptr) == MAPPED_FILE_INVALID_ARGUMENT);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, zero));
    CHECK(mapped_file_execute_read_batch(nullptr, &reads, 0, threads) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!reads.private_arena && !reads.private_status);
    CHECK(mapped_file_execute_read_batch(file, nullptr, 0, threads) == MAPPED_FILE_INVALID_ARGUMENT);
    OK(mapped_edit_batch_add_erase(&edits, 0, 1));
    CHECK(mapped_file_execute_edit_batch(nullptr, &edits) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(!edits.private_arena && !edits.private_status);
    CHECK(mapped_file_execute_edit_batch(file, nullptr) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_atomic_overwrite(nullptr, 0, "X", 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_atomic_overwrite(file, 0, nullptr, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_atomic_overwrite(file, 0, "123456789", 9) == MAPPED_FILE_INVALID_ARGUMENT);

    mapped_read_batch_clear(nullptr);
    mapped_edit_batch_clear(nullptr);
    CHECK(MAPPED_READ_BATCH_ADD_CALLBACK(nullptr, zero) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_edit_batch_add_erase(nullptr, 0, 1) == MAPPED_FILE_INVALID_ARGUMENT);

    // Failed appends must prevent an already queued edit from reaching disk.
    OK(mapped_edit_batch_add_overwrite(&edits, 0, "!", 1));
    CHECK(mapped_edit_batch_add_insert(&edits, 0, nullptr, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_edit_batch_add_erase(&edits, 0, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_edit_batch_clear(&edits);
    CHECK(mapped_edit_batch_add_erase(&edits, UINT64_MAX, 1) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_edit_batch_clear(&edits);
    CHECK(mapped_edit_batch_add_erase(&edits, 0, SIZE_MAX) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_edit_batch_clear(&edits);
    CHECK(mapped_edit_batch_add_overwrite(&edits, 0, "wide", (size_t)PTRDIFF_MAX) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_edit_batch_clear(&edits);
    OK(mapped_edit_batch_add_overwrite(&edits, 7, "XX", 2));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_ARGUMENT);
    expect(path, "ABCDEFGH");
    expect(backup, nullptr);
    mapped_edit_batch_clear(&edits);
    OK(mapped_edit_batch_add_overwrite(&edits, 0, "Z", 1));
    OK(mapped_file_execute_edit_batch(file, &edits));
    expect(path, "ZBCDEFGH");
    expect(backup, "ZBCDEFGH");
}

static atomic_uint visits[4101];

static mapped_file_status visit(const uint8_t *p, size_t n, size_t index)
{
    CHECK(n == 8 && p[index % n] == "ABCDEFGH"[index % n]);
    CHECK(atomic_fetch_add(&visits[index], 1) == 0);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(visit, (size_t, index));

static void chunked_reads(void)
{
    // Exercise partial final claims, the cap and reuse after a callback fails.
    const size_t counts[] = {63, 64, 65, 127, 128, 129, 255, 256, 257, 2047, 2048, 2049, 4101};
    mapped_read_batch batch = {.reuse = true};
    for (size_t j = 0; j < sizeof counts / sizeof *counts; ++j) {
        size_t count = counts[j];
        if (count == 4101) {
            for (size_t i = 0; i < count; ++i) {
                atomic_store(&visits[i], 0);
                if (i == 7) OK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, reject));
                else OK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, visit, i));
            }
            CHECK(mapped_file_execute_read_batch(file, &batch, 2, threads) == MAPPED_FILE_IO_ERROR);
            CHECK(!mapped_read_batch_size(&batch));
            // Job 8 follows the failing job within the same claimed range.
            CHECK(!atomic_load(&visits[8]));
        }
        for (size_t i = 0; i < count; ++i) {
            atomic_store(&visits[i], 0);
            OK(MAPPED_READ_BATCH_ADD_CALLBACK(&batch, visit, i));
        }
        OK(mapped_file_execute_read_batch(file, &batch, 0, threads));
        for (size_t i = 0; i < count; ++i) CHECK(atomic_load(&visits[i]) == 1);
    }
    mapped_read_batch_free(&batch);
}

static void read_cases(void)
{
    chunked_reads();
    size_t counts[] = {0, 1, threads - 1, threads, threads + 1, 64};
    for (unsigned i = 0; i < sizeof counts / sizeof *counts; ++i) {
        for (unsigned j = 0; j < 20; ++j) {
            queue_bytes(counts[i]);
            OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
            CHECK(calls == counts[i]);
            for (size_t k = 0; k < counts[i]; ++k) CHECK(output[k] == "ABCDEFGH"[k % 8]);
        }
    }
    mapped_read_batch_clear(&reads);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, zero));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, reject));
    CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_IO_ERROR);
#ifdef _WIN32
    CHECK(GetLastError() == 123);
#else
    CHECK(errno == 123);
#endif
    FILE *empty = OPEN(path, "wb");
    CHECK(empty && !fclose(empty));
    OK(mapped_file_refresh(file));
    queue_bytes(4);
    OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
}

static void edit_cases(void)
{
    char payload[] = "XY";
    OK(mapped_edit_batch_add_insert(&edits, 2, payload, 2));
    payload[0] = 'Q';
    OK(mapped_edit_batch_add_overwrite(&edits, 0, "!", 1));
    CHECK(mapped_edit_batch_size(&edits) == 2);
    OK(mapped_edit_batch_add_erase(&edits, 10, 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_ARGUMENT);
    mapped_edit_batch_clear(&edits);
    OK(mapped_edit_batch_add_insert(&edits, 2, payload, 2));
    payload[0] = 'X';
    OK(mapped_file_execute_edit_batch(file, &edits));
    expect(path, "ABQYCDEFGH");
    OK(mapped_file_execute_edit_batch(file, &edits));
    expect(path, "ABQYCDEFGH");
    for (size_t i = 0; i < 128; ++i) {
        char byte = (char)('A' + i % 26);
        OK(mapped_edit_batch_add_overwrite(&edits, i % 10, &byte, 1));
    }
    CHECK(mapped_edit_batch_size(&edits) == 128);
    OK(mapped_file_execute_edit_batch(file, &edits));
    CHECK(!edits.private_arena && !edits.private_status);
    expect(path, "QRSTUVWXOP");
    mapped_edit_batch_clear(&edits);
    OK(mapped_edit_batch_add_erase(&edits, 0, 10));
    OK(mapped_file_execute_edit_batch(file, &edits));
    FILE *empty = OPEN(path, "rb");
    CHECK(empty && fgetc(empty) == EOF && feof(empty) && !ferror(empty) && !fclose(empty));
    mapped_edit_batch_clear(&edits);
    OK(mapped_edit_batch_add_insert(&edits, 0, "ok", 2));
    OK(mapped_file_execute_edit_batch(file, &edits));
    expect(path, "ok");
}

static void read_only_handle(void)
{
    queue_bytes(4);
    OK(mapped_file_execute_read_batch(file, &reads, 1, threads));
    CHECK(calls == 4 && !memcmp(output, "ABCD", 4));
    OK(mapped_file_execute_edit_batch(file, &edits));
    OK(mapped_file_execute_atomic_overwrite(file, 0, nullptr, 0));
    OK(mapped_edit_batch_add_overwrite(&edits, 0, "X", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_STATE);
    CHECK(!edits.private_arena && !mapped_edit_batch_size(&edits));
    CHECK(mapped_file_execute_atomic_overwrite(file, 0, "Y", 1) == MAPPED_FILE_INVALID_STATE);
    expect(path, "ABCDEFGH");
    expect(backup, nullptr);

    seed(backup, "keep");
    OK(mapped_file_refresh(file));
    edits.reuse = true;
    OK(mapped_edit_batch_add_insert(&edits, 0, "Z", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_STATE);
    CHECK(edits.private_arena && !mapped_edit_batch_size(&edits));
    OK(mapped_edit_batch_add_erase(&edits, 0, 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_STATE);
    queue_bytes(8);
    OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
    CHECK(calls == 8 && !memcmp(output, "ABCDEFGH", 8));
    OK(mapped_file_close(file, true));
    file = nullptr;
    expect(path, "ABCDEFGH");
    expect(backup, "keep");
    CHECK(!remove(backup));
}

static void backup_cases(void)
{
    OK(mapped_file_execute_edit_batch(file, &edits));
    OK(mapped_file_execute_atomic_overwrite(file, 0, nullptr, 0));
    expect(backup, nullptr);
    seed(backup, "keep");
    queue_bytes(4);
    OK(mapped_file_execute_read_batch(file, &reads, 3, threads));
    CHECK(calls == 4 && !memcmp(output, "ABCD", 4));
    expect(backup, "keep");
    OK(mapped_file_close(file, true));
    expect(backup, "keep");

    OK(mapped_file_open(&file, path, backup));
    OK(mapped_edit_batch_add_insert(&edits, 0, "X", 1));
    OK(mapped_file_execute_edit_batch(file, &edits));
    expect(path, "XABCDEFGH");
    expect(backup, "XABCDEFGH");
    OK(mapped_edit_batch_add_erase(&edits, 2, 2));
    OK(mapped_edit_batch_add_overwrite(&edits, 8, "!", 1));
    OK(mapped_file_execute_edit_batch(file, &edits));
    expect(path, "XADEFG!");
    expect(backup, "XADEFG!");
    OK(mapped_file_close(file, false));
    expect(backup, "XADEFG!");

    OK(mapped_file_open(&file, path, backup));
    OK(mapped_file_execute_atomic_overwrite(file, 1, "a", 1));
    expect(backup, "XaDEFG!");
    OK(mapped_file_close(file, true));
    expect(backup, nullptr);
    OK(mapped_file_open(&file, path, backup));
    OK(mapped_file_execute_atomic_overwrite(file, 0, "x", 1));
    CHECK(!rename(backup, other));
    seed(backup, "foreign");
    CHECK(mapped_file_close(file, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
    expect(backup, "foreign");
    expect(other, "xaDEFG!");
    CHECK(!remove(backup) && !remove(other));
    OK(mapped_file_open(&file, path, backup));
}

static void backup_source_alias(void)
{
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        mapped_file *candidate;
        OK(mapped_file_open(&candidate, path, backup));
        OK(mapped_file_execute_atomic_overwrite(candidate, 0, "Y", 1));
        CHECK(!rename(path, other));
        bool aliased = scenario < 2;
        if (aliased) {
#ifdef _WIN32
            // Windows developer mode is not required for a hard link.
            CHECK(CreateHardLinkA(path, backup, nullptr));
#else
            if (symlink(backup, path)) {
#ifdef __ANDROID__
                // Emulated shared storage has no symlinks. Still verify an
                // unverifiable source name protects the retained backup.
                CHECK(errno == EPERM || errno == ENOSYS || errno == EOPNOTSUPP || errno == EACCES);
                aliased = false;
#else
                CHECK(false);
#endif
            }
#endif
            if (scenario == 1 && aliased)
                CHECK(mapped_file_refresh(candidate) == MAPPED_FILE_INVALID_ARGUMENT);
        }
        CHECK(mapped_file_close(candidate, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
        expect(other, "YaDEFG!");
        expect(backup, "YaDEFG!");
        if (aliased) {
            expect(path, "YaDEFG!");
            CHECK(!remove(path));
        }
        CHECK(!rename(other, path) && !remove(backup));
    }
}

static void backup_recovery(void)
{
    mapped_file *candidate;
    seed(path, "ABCDEFGH");
    OK(mapped_file_open(&candidate, path, backup));
    OK(mapped_file_execute_atomic_overwrite(candidate, 0, "P", 1));
    CHECK(!rename(path, other) && !rename(backup, path));
    OK(mapped_file_refresh(candidate));
    expect(backup, nullptr);
    OK(mapped_edit_batch_add_overwrite(&edits, 1, "Q", 1));
    OK(mapped_file_execute_edit_batch(candidate, &edits));
    expect(path, "PQCDEFGH");
    expect(backup, "PQCDEFGH");
    OK(mapped_file_close(candidate, true));
    expect(path, "PQCDEFGH");
    expect(backup, nullptr);
    CHECK(!remove(other));

    // Neither a failed write nor accepting a replacement for reads makes
    // the old recovery copy disposable.
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        OK(mapped_file_open(&candidate, path, backup));
        OK(mapped_file_execute_atomic_overwrite(candidate, 0, "X", 1));
        CHECK(!rename(path, other));
        seed(path, "unrelated");
        if (scenario == 1)
            CHECK(mapped_file_execute_atomic_overwrite(candidate, 0, "!", 1) == MAPPED_FILE_REPLACED);
        if (scenario == 2) OK(mapped_file_refresh(candidate));
        CHECK(mapped_file_close(candidate, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
        expect(backup, "XQCDEFGH");
        expect(path, "unrelated");
        CHECK(!remove(backup) && !remove(path) && !rename(other, path));
    }
}

static void stale_backup(void)
{
    for (unsigned scenario = 0; scenario < 5; ++scenario) {
        seed(path, "ABCDEFGH");
        mapped_file *candidate;
        OK(mapped_file_open(&candidate, path, backup));
        OK(mapped_file_execute_atomic_overwrite(candidate, 0, "X", 1));
        seed(path, "cut!");
        // Exercise direct close, a rejected write, a successful read, refresh,
        // and finally a new confirmed write that makes deletion safe again.
        if (scenario == 1)
            CHECK(mapped_file_execute_atomic_overwrite(candidate, 0, "!", 1) == MAPPED_FILE_CHANGED);
        if (scenario == 2) {
            queue_bytes(4);
            OK(mapped_file_execute_read_batch(candidate, &reads, 0, threads));
            CHECK(calls == 4 && !memcmp(output, "cut!", 4));
        }
        if (scenario >= 3) OK(mapped_file_refresh(candidate));
        if (scenario == 4) {
            OK(mapped_file_execute_atomic_overwrite(candidate, 0, "Y", 1));
            expect(backup, "Yut!");
            OK(mapped_file_close(candidate, true));
            expect(backup, nullptr);
            expect(path, "Yut!");
        } else {
            CHECK(mapped_file_close(candidate, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
            expect(backup, "XBCDEFGH");
            expect(path, "cut!");
            CHECK(!remove(backup));
        }
    }
}

static void atomic_cases(void)
{
    seed(backup, "keep");
    OK(mapped_file_execute_atomic_overwrite(file, 2, "xyz", 3));
    expect(path, "ABxyzFGH");
    OK(mapped_file_execute_atomic_overwrite(file, 7, "!", 1));
    expect(path, "ABxyzFG!");
    CHECK(mapped_file_execute_atomic_overwrite(file, 7, "!!", 2) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_atomic_overwrite(file, UINT64_MAX, "x", 1) == MAPPED_FILE_INVALID_ARGUMENT);
    seed(path, "abcdefghijklm");
    OK(mapped_file_refresh(file));
    CHECK(mapped_file_execute_atomic_overwrite(file, 7, "xy", 2) == MAPPED_FILE_INVALID_ARGUMENT);
    CHECK(mapped_file_execute_atomic_overwrite(file, 12, "x", 1) == MAPPED_FILE_INVALID_ARGUMENT);
    OK(mapped_file_execute_atomic_overwrite(file, 8, "1234", 4));
    expect(path, "abcdefgh1234m");
    expect(backup, "abcdefgh1234m");
}

static mapped_file_status report_status(const uint8_t *p, size_t n, mapped_file_status status)
{
    CHECK(n && p[0] == 'A');
    ++calls;
    return status;
}
MAPPED_READ_DEFINE_CALLBACK(report_status, (mapped_file_status, status));

static void make_replacement_directory(void)
{
    CHECK(!rename(path, other));
#ifdef _WIN32
    CHECK(CreateDirectoryA(path, nullptr));
#else
    CHECK(!mkdir(path, 0700));
#endif
}

static void restore_original_name(void)
{
#ifdef _WIN32
    CHECK(RemoveDirectoryA(path));
#else
    CHECK(!rmdir(path));
#endif
    CHECK(!rename(other, path));
    queue_bytes(1);
    CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_INVALID_STATE);
    OK(mapped_file_refresh(file));
}

static mapped_file_status replace_with_directory(const uint8_t *p, size_t n)
{
    CHECK(n == 8 && p[0] == 'A');
    make_replacement_directory();
    ++calls;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(replace_with_directory);

#ifdef _WIN32
static void readonly_cases(void)
{
    DWORD flags = GetFileAttributesA(path);
    CHECK(flags != INVALID_FILE_ATTRIBUTES && SetFileAttributesA(path, flags | FILE_ATTRIBUTE_READONLY));
    OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_IO_ERROR);
    CHECK(GetLastError() == ERROR_ACCESS_DENIED);
    CHECK(SetFileAttributesA(path, flags));
    // The same object remains usable without a refresh.
    OK(mapped_file_execute_atomic_overwrite(file, 0, "A", 1));

    CHECK(!rename(path, other));
    seed(path, "not same");
    flags = GetFileAttributesA(path);
    CHECK(flags != INVALID_FILE_ATTRIBUTES && SetFileAttributesA(path, flags | FILE_ATTRIBUTE_READONLY));
    OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_REPLACED);
    CHECK(SetFileAttributesA(path, flags));
    OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_INVALID_STATE);
    expect(path, "not same");
    CHECK(!remove(path) && !rename(other, path));
    OK(mapped_file_refresh(file));
}

static mapped_file_status replay_after_mtime(const uint8_t *data, size_t size, unsigned *tentative)
{
    *tentative = 0;
    CHECK(size == 8 && data[0] == 'A');
    ++*tentative;
    if (++calls == 1) {
        HANDLE h = CreateFileA(path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        FILETIME old;
        CHECK(h != INVALID_HANDLE_VALUE && GetFileTime(h, nullptr, nullptr, &old));
        ULARGE_INTEGER time = {.LowPart = old.dwLowDateTime, .HighPart = old.dwHighDateTime};
        time.QuadPart += 100000000;
        FILETIME newer = {time.LowPart, time.HighPart};
        CHECK(SetFileTime(h, nullptr, nullptr, &newer) && CloseHandle(h));
    }
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(replay_after_mtime, (unsigned *, tentative));

static void windows_replay(void)
{
    unsigned tentative = 0;
    calls = 0;
    mapped_read_batch_clear(&reads);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, replay_after_mtime, &tentative));
    OK(mapped_file_execute_read_batch(file, &reads, 1, threads));
    CHECK(calls == 2 && tentative == 1);
}
#endif

static void metadata_cases(void)
{
    const mapped_file_status reserved[] = {
        MAPPED_FILE_PARTIAL_WRITE, MAPPED_FILE_WRITE_UNCONFIRMED, MAPPED_FILE_BACKUP_FAILED,
        MAPPED_FILE_BACKUP_CLEANUP_FAILED, MAPPED_FILE_GUARD_FAILED,
        MAPPED_FILE_WRITE_COMMITTED_GUARD_FAILED
    };
    for (size_t i = 0; i < sizeof reserved / sizeof *reserved; ++i) {
        mapped_read_batch_clear(&reads);
        OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, report_status, reserved[i]));
        CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_INVALID_ARGUMENT);
    }
    const mapped_file_status reported[] = {MAPPED_FILE_CHANGED, MAPPED_FILE_REPLACED, MAPPED_FILE_FAULT};
    for (size_t i = 0; i < sizeof reported / sizeof *reported; ++i) {
        mapped_read_batch_clear(&reads);
        OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, report_status, reported[i]));
        calls = 0;
        CHECK(mapped_file_execute_read_batch(file, &reads, 3, threads) == reported[i] && calls == 1);
        queue_bytes(1);
        OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
        CHECK(calls == 1 && output[0] == 'A');
    }
    queue_bytes(1);
    seed(path, "AB");
    OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
    CHECK(calls == 1 && output[0] == 'A');
    queue_bytes(1);
    CHECK(!rename(path, other));
    CHECK(mapped_file_refresh(file) == MAPPED_FILE_IO_ERROR);
    seed(path, "CD");
    CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_REPLACED && !calls);
    OK(mapped_file_refresh(file));
    queue_bytes(1);
    OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
    CHECK(output[0] == 'C' && !remove(other));
    for (int i = 0; i < 2; ++i) {
        seed(path, "ABCDEFGH");
        OK(mapped_file_refresh(file));
        seed(path, "short");
        if (!i) OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
        CHECK((i ? mapped_file_execute_atomic_overwrite(file, 0, "K", 1) : mapped_file_execute_edit_batch(file, &edits))
              == MAPPED_FILE_CHANGED);
        OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
        CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_CHANGED);
        CHECK(mapped_file_execute_atomic_overwrite(file, 0, "K", 1) == MAPPED_FILE_CHANGED);
        mapped_read_batch_clear(&reads);
        OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, reject));
        CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_IO_ERROR);
        OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
        CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_CHANGED);
        expect(path, "short");
        queue_bytes(5);
        OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
        CHECK(calls == 5 && !memcmp(output, "short", 5));
        CHECK(mapped_file_execute_atomic_overwrite(file, 0, "K", 1) == MAPPED_FILE_CHANGED);
        OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
        CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_CHANGED);
        OK(mapped_file_refresh(file));
        if (i) {
            OK(mapped_file_execute_atomic_overwrite(file, 0, "K", 1));
            expect(path, "Khort");
        } else {
            OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
            OK(mapped_file_execute_edit_batch(file, &edits));
            expect(path, "Qhort");
        }
        CHECK(!rename(path, other));
        seed(path, "other");
        if (!i) OK(mapped_edit_batch_add_overwrite(&edits, 0, "Q", 1));
        CHECK((i ? mapped_file_execute_atomic_overwrite(file, 0, "K", 1) : mapped_file_execute_edit_batch(file, &edits))
              == MAPPED_FILE_REPLACED);
        queue_bytes(1);
        CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_INVALID_STATE);
        expect(path, "other");
        CHECK(!remove(other));
    }

    seed(path, "ABCDEFGH");
    OK(mapped_file_refresh(file));
    // The last staged write was to the previous source, before replacement.
    CHECK(mapped_file_close(file, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
    expect(backup, "Khort");
    CHECK(!remove(backup));
    OK(mapped_file_open(&file, path, backup));
    queue_bytes(1);
    make_replacement_directory();
    CHECK(mapped_file_execute_read_batch(file, &reads, 3, threads) == MAPPED_FILE_REPLACED && !calls);
    restore_original_name();
    mapped_read_batch_clear(&reads);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, replace_with_directory));
    CHECK(mapped_file_execute_read_batch(file, &reads, 3, threads) == MAPPED_FILE_REPLACED && calls == 1);
    restore_original_name();
#ifdef _WIN32
    readonly_cases();
    windows_replay();
    // The replay accepted an external timestamp change after the last
    // confirmed write. Closing must preserve the older staged version.
    CHECK(mapped_file_close(file, true) == MAPPED_FILE_BACKUP_CLEANUP_FAILED);
    expect(backup, "ABCDEFGH");
    CHECK(!remove(backup));
    OK(mapped_file_open(&file, path, backup));
#endif
}

static atomic_uint arrived;
static uintptr_t ids[4];

static mapped_file_status identify(const uint8_t *p, size_t n, uintptr_t *id)
{
    CHECK(n == 8 && p[0] == 'A');
#ifdef _WIN32
    *id = GetCurrentThreadId();
#else
    *id = (uintptr_t)pthread_self();
#endif
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(identify, (uintptr_t *, id));

#ifndef _WIN32
static mapped_file_status ignore_view(const uint8_t *p, size_t n)
{
    (void)p;
    (void)n;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(ignore_view);

static mapped_file_status truncate_on_worker(const uint8_t *p, size_t n)
{
    CHECK(n == 8 && !truncate(path, 0));
    volatile uint8_t byte = *(const volatile uint8_t *)(p + n - 1);
    (void)byte;
    _Exit(17);
}
MAPPED_READ_DEFINE_CALLBACK(truncate_on_worker);
#endif

static void large_pool(void)
{
    uintptr_t previous[130] = {0}, observed[130];
    const size_t sizes[] = {1, 4, 128, 129, 130, 2, 130};
    reads.reuse = true;
    for (size_t step = 0; step < sizeof sizes / sizeof *sizes; ++step) {
        size_t count = sizes[step];
        memset(observed, 0, sizeof observed);
        for (size_t i = 0; i < count; ++i)
            OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, identify, &observed[i]));
        OK(mapped_file_execute_read_batch(file, &reads, 0, SIZE_MAX));
        for (size_t i = 0; i < count; ++i) {
            CHECK(observed[i] && (!previous[i] || previous[i] == observed[i]));
            for (size_t j = 0; j < i; ++j) CHECK(observed[i] != observed[j]);
            previous[i] = observed[i];
        }
#ifndef _WIN32
        if (count == 129 || count == 130) {
            // Each participant owns its first job. Fault the last worker
            // past the old slot boundary while the other jobs ignore the view.
            for (size_t i = 1; i < count; ++i)
                OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, ignore_view));
            OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, truncate_on_worker));
            CHECK(mapped_file_execute_read_batch(file, &reads, 0, count) == MAPPED_FILE_CHANGED);
            seed(path, "ABCDEFGH");
            OK(mapped_file_refresh(file));
        }
#endif
    }
}

static mapped_file_status parallel(const uint8_t *p, size_t n, size_t index)
{
    CHECK(n && p[0] == 'A');
#ifdef _WIN32
    ids[index] = GetCurrentThreadId();
#else
    ids[index] = (uintptr_t)pthread_self();
#endif
    ++arrived;
    while (arrived < threads) {
#ifdef _WIN32
        Sleep(1);
#else
        usleep(1000);
#endif
    }
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(parallel, (size_t, index));

static atomic_bool scope_entered, batches_created;

static void poll_pause(void)
{
#ifdef _WIN32
    Sleep(1);
#else
    usleep(1000);
#endif
}

#ifdef _WIN32
static unsigned __stdcall create_batches(void *unused)
#else
static void *create_batches(void *unused)
#endif
{
    (void)unused;
    while (!scope_entered) poll_pause();
    mapped_read_batch r = {0};
    mapped_edit_batch e = {0};


    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&r, zero));
    OK(mapped_edit_batch_add_overwrite(&e, 0, "x", 1));
    mapped_read_batch_free(&r);
    mapped_edit_batch_free(&e);
    batches_created = true;
    return 0;
}

static mapped_file_status hold_scope(const uint8_t *p, size_t n)
{
    CHECK(n && p[0] == 'A');
    scope_entered = true;
    // The other thread must be able to build its own batches while we hold
    // the execution gate. A bounded wait makes a gate regression fail.
    for (unsigned i = 0; i < 2000 && !batches_created; ++i) poll_pause();
    CHECK(batches_created);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(hold_scope);

static void concurrency(void)
{
    uintptr_t first[4] = {};
    for (int j = 0; j < 10; ++j) {
        arrived = 0;
        for (size_t i = 0; i < threads; ++i)
            OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, parallel, i));
        OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
        for (size_t i = 0; i < threads; ++i) {
            if (!j) first[i] = ids[i];
            CHECK(ids[i] == first[i]);
            for (size_t k = 0; k < i; ++k) CHECK(ids[i] != ids[k]);
        }
    }
    scope_entered = batches_created = false;
    mapped_read_batch_clear(&reads);
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, hold_scope));
#ifdef _WIN32
    HANDLE creator = (HANDLE)_beginthreadex(nullptr, 0, create_batches, nullptr, 0, nullptr);
    CHECK(creator);
#else
    pthread_t creator;
    CHECK(!pthread_create(&creator, nullptr, create_batches, nullptr));
#endif
    OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
#ifdef _WIN32
    CHECK(WaitForSingleObject(creator, 5000) == WAIT_OBJECT_0 && CloseHandle(creator));
#else
    CHECK(!pthread_join(creator, nullptr));
#endif
}

#ifndef _WIN32
static volatile uint8_t observed;
static mapped_file_status truncate_view(const uint8_t *p, size_t n)
{
    CHECK(n == 8 && !truncate(path, 0));
    observed = *(const volatile uint8_t *)p;
    return MAPPED_FILE_IO_ERROR;
}
MAPPED_READ_DEFINE_CALLBACK(truncate_view);
#else
static atomic_bool worker_held, raising, released, worker_done;

static unsigned __stdcall observer(void *unused)
{
    (void)unused;
    while (!raising) Sleep(1);
    Sleep(30);
    CHECK(worker_held && !worker_done);
    released = true;
    return 0;
}

static mapped_file_status stall(const uint8_t *p, size_t n)
{
    worker_held = true;
    while (!released) Sleep(1);
    CHECK(n == 8 && p[7] == 'H');
    worker_done = true;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(stall);

static mapped_file_status raise_exception(const uint8_t *p, size_t n)
{
    CHECK(n && p[0]);
    if (threads > 1) {
        while (!worker_held) Sleep(1);
        raising = true;
    }
    RaiseException(0xe0123456, 0, 0, nullptr);
    return MAPPED_FILE_IO_ERROR;
}
MAPPED_READ_DEFINE_CALLBACK(raise_exception);
#endif

static void faults(void)
{
#ifndef _WIN32
    struct sigaction before, after, ignored = {.sa_handler = SIG_IGN};
    CHECK(!sigemptyset(&ignored.sa_mask) && !sigaction(SIGBUS, &ignored, &before));
    queue_bytes(4);
    CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_GUARD_FAILED && !calls);
    CHECK(!sigaction(SIGBUS, &before, nullptr));
    sigset_t block, saved;
    CHECK(!sigemptyset(&block) && !sigaddset(&block, SIGBUS));
    CHECK(!pthread_sigmask(SIG_BLOCK, &block, &saved));
    queue_bytes(4);
    CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_GUARD_FAILED);
    CHECK(!pthread_sigmask(SIG_SETMASK, &saved, nullptr));
    mapped_read_batch_clear(&reads);
    if (threads > 1) OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, zero));
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, truncate_view));
    CHECK(mapped_file_execute_read_batch(file, &reads, 0, threads) == MAPPED_FILE_CHANGED);
    CHECK(!sigaction(SIGBUS, nullptr, &after) && before.sa_handler == after.sa_handler);
    expect(backup, nullptr);
    seed(path, "ABCDEFGH");
    OK(mapped_file_refresh(file));
#else
    OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, raise_exception));
    HANDLE thread = nullptr;
    if (threads > 1) {
        worker_held = raising = released = worker_done = false;
        OK(MAPPED_READ_BATCH_ADD_CALLBACK(&reads, stall));
        thread = (HANDLE)_beginthreadex(nullptr, 0, observer, nullptr, 0, nullptr);
        CHECK(thread);
    }
    __try {
        (void)mapped_file_execute_read_batch(file, &reads, 0, threads);
        CHECK(false);
    } __except (GetExceptionCode() == 0xe0123456 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        if (thread) {
            CHECK(worker_done && WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
            CHECK(CloseHandle(thread));
        }
        expect(backup, nullptr);
    }
#endif
    queue_bytes(4);
    OK(mapped_file_execute_read_batch(file, &reads, 0, threads));
    CHECK(output[3] == 'D');
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *mode = argv[1];
    snprintf(path, sizeof path, "batch-%lu-%s", (unsigned long)PID, mode);
    snprintf(backup, sizeof backup, "%s.bak", path);
    snprintf(other, sizeof other, "%s.old", path);
    OK(mapped_file_executor_shutdown());
    const char *lock_path = getenv("MFIO_SIGNAL_LOCK_PATH");
    OK(lock_path ? mapped_file_executor_set_lock_path(lock_path) : mapped_file_executor_set_single_instance());
    for (threads = 1; threads <= 4; threads *= 2) {
        seed(path, "ABCDEFGH");
        OK(mapped_file_open(&file, path, !strcmp(mode, "read_only") ? nullptr : backup));
        if (!strcmp(mode, "read_only")) read_only_handle();
        else if (!strcmp(mode, "large_pool")) large_pool();
        else if (!strcmp(mode, "api")) api();
        else if (!strcmp(mode, "reusable")) reusable();
        else if (!strcmp(mode, "invalid")) invalid_inputs();
        else if (!strcmp(mode, "reads")) read_cases();
        else if (!strcmp(mode, "edits")) edit_cases();
        else if (!strcmp(mode, "backup")) {
            backup_cases();
            OK(mapped_file_close(file, true));
            backup_source_alias();
            backup_recovery();
            stale_backup();
            OK(mapped_file_open(&file, path, backup));
        }
        else if (!strcmp(mode, "atomic")) atomic_cases();
        else if (!strcmp(mode, "metadata")) metadata_cases();
        else if (!strcmp(mode, "concurrency")) concurrency();
        else if (!strcmp(mode, "fault")) faults();
        else CHECK(false);
        mapped_read_batch_free(&reads);
        mapped_edit_batch_free(&edits);
        OK(mapped_file_close(file, true));
        CHECK(!remove(path));
        if (!strcmp(mode, "large_pool")) break;
    }
    OK(mapped_file_executor_shutdown());
    OK(mapped_file_executor_shutdown());
    printf("PASS %s (%s)\n", mode, !strcmp(mode, "large_pool") ? "up to 130 participants" : "1/2/4 threads");
}
