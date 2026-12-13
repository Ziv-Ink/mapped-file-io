// Exercise per-attempt error reporting independently of platform-specific storage fixtures.
#define _POSIX_C_SOURCE 200809L
#include "../mapped_file_io.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static void fault(const char *path, const uint8_t *data, size_t source_size)
{
#ifdef _WIN32
    (void)path;
    (void)source_size;
    ULONG_PTR args[] = {0, (ULONG_PTR)data, 0};
    RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, args);
#else
    off_t size = (off_t)source_size;
    CHECK(truncate(path, size - 65536) == 0);
    (void)((const volatile uint8_t *)data)[size - 1];
#endif
    abort();
}

static void create_fixture(const char *path)
{
    FILE *f = fopen(path, "wb");
    CHECK(f && fseek(f, 3 * 65536 - 1, SEEK_SET) == 0 && fputc('x', f) == 'x' && fclose(f) == 0);
}

static void run(const char *path, unsigned budget, unsigned faults)
{
    volatile unsigned attempts = 0;
    unsigned failures = 0;
    create_fixture(path);
    mapped_file_status scope_status;
    MAPPED_FILE_READ(path, data, size, budget, scope_status) {
        CHECK(failures == attempts);  // Previous failure hook ran before reentry.
        if (++attempts <= faults) {
            CHECK(size > 0);
            fault(path, data, size);
        }
    } ON_ERROR {
        CHECK(scope_status == MAPPED_FILE_FAULT);
        ++failures;
        // Reuse the outer output while performing recovery work.
        MAPPED_FILE_READ(path, bytes, length, 0, scope_status) {
            CHECK(length > 0);
        } ON_ERROR { abort(); }
        CHECK(scope_status == MAPPED_FILE_OK);  // Failed attempt already released its lease.
    }
    CHECK(attempts == 1 + (faults < budget ? faults : budget));
    CHECK(failures == (faults > budget ? budget + 1 : faults));
    CHECK(scope_status == (faults > budget ? MAPPED_FILE_FAULT : MAPPED_FILE_OK));
    CHECK(remove(path) == 0);
}

static void explicit_exits(void)
{
    const char *path = "explicit-exits.bin";
    create_fixture(path);
    mapped_file_status status;
    unsigned failures = 0;
    volatile unsigned evaluations = 0;
    const mapped_file_status mfio_reason = MAPPED_FILE_CHANGED;
    MAPPED_FILE_READ(path, data, size, 2, status) {
        for (;;) {
            switch (failures) {
                case 0: RETRY((++evaluations, mfio_reason));
                default: EXIT((++evaluations, mfio_reason));
            }
            abort();
        }
        abort();
    } ON_ERROR {
        CHECK(status == mfio_reason);
        ++failures;
    }
    CHECK(status == mfio_reason && failures == 2 && evaluations == 2);

    failures = 0;
    MAPPED_FILE_READ(path, data, size, 2, status) {
        EXIT(MAPPED_FILE_FAULT);
    } ON_ERROR {
        CHECK(status == MAPPED_FILE_FAULT);
        ++failures;
    }
    CHECK(failures == 1 && status == MAPPED_FILE_FAULT);

    failures = 0;
    MAPPED_FILE_WRITE(path, data, size, 1, status) {
        if (!failures) RETRY(MAPPED_FILE_CHANGED);
    } ON_ERROR {
        CHECK(status == MAPPED_FILE_CHANGED);
        ++failures;
    }
    CHECK(status == MAPPED_FILE_OK && failures == 1);

    failures = 0;
    MAPPED_FILE_READ(path, data, size, 1, status) {
        RETRY(MAPPED_FILE_CHANGED);
    } ON_ERROR { ++failures; }
    CHECK(status == MAPPED_FILE_CHANGED && failures == 2);

    failures = 0;
    MAPPED_FILE_WRITE(path, data, size, 2, status) {
        CHECK(mapped_file_overwrite(0, "x", 1) == MAPPED_FILE_OK);
        RETRY(MAPPED_FILE_CHANGED);
    } ON_ERROR { ++failures; }
    CHECK(status == MAPPED_FILE_PARTIAL_WRITE && failures == 1);
    CHECK(remove(path) == 0);
}

int main(void)
{
#ifdef __ANDROID__
    struct sigaction action = {.sa_handler = SIG_DFL};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGBUS, &action, nullptr) == 0);
#endif
    mapped_file_status status;
    unsigned open_failures = 0;
    MAPPED_FILE_READ("missing-dir/file", data, size, 2, status) { abort(); }
    ON_ERROR {
        CHECK(status == MAPPED_FILE_IO_ERROR);
        ++open_failures;
    }
    CHECK(open_failures == 1 && status == MAPPED_FILE_IO_ERROR);
    explicit_exits();
    run("no-fault.bin", 2, 0);
    run("retry-zero.bin", 0, 1);
    run("retry-success.bin", 2, 2);
    run("retry-exhausted.bin", 1, 2);
    puts("PASS automatic retry, budget exhaustion and per-attempt error hooks");
}
