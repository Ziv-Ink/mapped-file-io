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
        uint8_t surviving[max_initial];
        memcpy(surviving, initial, initial_length);
        bool removed[max_initial] = {};
        struct { size_t at, count; uint8_t bytes[max_edit]; } inserted[edits_per_trial];
        size_t inserts = 0;
        FILE *file = fopen(original, "wbx");
        CHECK(file && fwrite(initial, 1, initial_length, file) == initial_length && fclose(file) == 0);

        mapped_file_status status = MAPPED_FILE_OK;
        MAPPED_FILE_WRITE(original, status, with_backup ? backup : nullptr) {
            for (step = 0; step < edits_per_trial; ++step) {
                enum edit_kind kind = (enum edit_kind)(next_random() % 3);
                size_t at = next_random() % (initial_length + 1);
                size_t count = next_random() % (max_edit + 1);
                if (kind != insert && count > initial_length - at) count = initial_length - at;
                uint8_t payload[max_edit];
                random_bytes(payload, count);
                switch (kind) {
                case overwrite:
                    memcpy(surviving + at, payload, count);
                    CHECK(mapped_file_overwrite(at, payload, count) == MAPPED_FILE_OK);
                    break;
                case insert:
                    inserted[inserts].at = at;
                    inserted[inserts].count = count;
                    memcpy(inserted[inserts++].bytes, payload, count);
                    CHECK(mapped_file_insert(at, payload, count) == MAPPED_FILE_OK);
                    break;
                case erase:
                    for (size_t j = 0; j < count; ++j) removed[at + j] = true;
                    CHECK(mapped_file_erase(at, count) == MAPPED_FILE_OK);
                    break;
                }
            }
        } END_WRITE;
        CHECK(status == MAPPED_FILE_OK);
        size_t length = 0;
        for (size_t at = 0; at <= initial_length; ++at) {
            for (size_t i = 0; i < inserts; ++i) {
                if (inserted[i].at != at) continue;
                memcpy(expected + length, inserted[i].bytes, inserted[i].count);
                length += inserted[i].count;
            }
            if (at < initial_length && !removed[at]) expected[length++] = surviving[at];
        }
        check_bytes(original, expected, length);
        if (with_backup) {
            check_bytes(backup, initial, initial_length);
            CHECK(remove(backup) == 0);
        }
        CHECK(remove(original) == 0);
    }
    puts("PASS 256 generated sequences, 4096 original-offset edits, 32 pre-edit backups");
}
