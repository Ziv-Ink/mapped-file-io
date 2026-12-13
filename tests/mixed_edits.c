#include "../mapped_file_io.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <share.h>
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

enum { trials = 256, edits_per_trial = 16, max_initial = 128, max_edit = 16,
       capacity = max_initial + edits_per_trial * max_edit };
enum edit_kind { overwrite, insert, erase };
static uint32_t random_state = 231123;
static unsigned trial, step;

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "mixed edits seed 231123, trial %u, step %u, line %d: %s\n", \
                trial, step, __LINE__, #x); \
        exit(1); \
    } \
} while (0)

static uint32_t next_random(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static void random_bytes(uint8_t *bytes, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        bytes[i] = (uint8_t)next_random();
}

static void check_bytes(const char *path, const uint8_t *expected, size_t length)
{
#ifdef _WIN32
    FILE *file = _fsopen(path, "rb", _SH_DENYNO);
#else
    FILE *file = fopen(path, "rb");
#endif
    CHECK(file);
    uint8_t bytes[capacity];
    CHECK(fread(bytes, 1, length, file) == length);
    CHECK(memcmp(bytes, expected, length) == 0);
    CHECK(fgetc(file) == EOF && !ferror(file) && fclose(file) == 0);
}

static size_t apply_edit(uint8_t *expected, size_t length, enum edit_kind kind,
                         size_t at, const uint8_t *payload, size_t count)
{
    // Build the expected result separately from the file and its mapping.
    uint8_t next[capacity];
    size_t removed = kind == insert ? 0 : count;
    size_t added = kind == erase ? 0 : count;
    size_t tail = length - at - removed;
    size_t result = at + added + tail;
    CHECK(result <= sizeof next);
    memcpy(next, expected, at);
    memcpy(next + at, payload, added);
    memcpy(next + at + added, expected + at + removed, tail);
    memcpy(expected, next, result);
    return result;
}

int main(void)
{
#ifdef __ANDROID__
    struct sigaction action = {.sa_handler = SIG_DFL};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGBUS, &action, nullptr) == 0);
#endif
#ifdef _WIN32
    unsigned long pid = GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    for (trial = 0; trial < trials; ++trial) {
        step = 0;
        char original[64], backup[64];
        snprintf(original, sizeof original, "mixed-%lu-%u", pid, trial);
        snprintf(backup, sizeof backup, "mixed-%lu-%u-before", pid, trial);
        bool with_backup = trial % 8 == 0;
        size_t initial_length = trial % 16 == 0 ? 0 : next_random() % (max_initial + 1);
        uint8_t initial[max_initial], expected[capacity];
        random_bytes(initial, initial_length);
        memcpy(expected, initial, initial_length);
        size_t length = initial_length;
        FILE *file = fopen(original, "wbx");
        CHECK(file && fwrite(initial, 1, initial_length, file) == initial_length && fclose(file) == 0);

        mapped_file_status status = MAPPED_FILE_OK;
        MAPPED_FILE_WRITE(original, file_bytes, file_size, 0, status, with_backup ? backup : nullptr) {
            for (step = 0; step < edits_per_trial; ++step) {
                enum edit_kind kind = (enum edit_kind)(next_random() % 3);
                size_t at = next_random() % (length + 1);
                size_t count = next_random() % (max_edit + 1);
                if (kind != insert && count > length - at) count = length - at;
                uint8_t payload[max_edit];
                random_bytes(payload, count);
                switch (kind) {
                case overwrite:
                    CHECK(mapped_file_overwrite(at, payload, count) == MAPPED_FILE_OK);
                    break;
                case insert:
                    CHECK(mapped_file_insert(at, payload, count) == MAPPED_FILE_OK);
                    break;
                case erase:
                    CHECK(mapped_file_erase(at, count) == MAPPED_FILE_OK);
                    break;
                }
                length = apply_edit(expected, length, kind, at, payload, count);
                CHECK(file_size == length);
                CHECK(length ? memcmp(file_bytes, expected, length) == 0 : file_bytes == nullptr);
            }
        } ON_ERROR {}
        CHECK(status == MAPPED_FILE_OK);
        check_bytes(original, expected, length);
        if (with_backup) {
            check_bytes(backup, initial, initial_length);
            CHECK(remove(backup) == 0);
        }
        CHECK(remove(original) == 0);
    }
    puts("PASS 256 generated sequences, 4096 sequential edits, 32 pre-edit backups");
}
