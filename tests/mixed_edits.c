#include "../mapped_file_io.h"
#include <errno.h>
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

enum { max_initial = 65537, max_edit = 8193, edits_per_trial = 64,
       capacity = max_initial + edits_per_trial * max_edit };
enum edit_kind { overwrite, insert, erase };
static uint32_t random_state = 231123;
static unsigned trial, step;

static const char *lock_path;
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
    static uint8_t bytes[capacity];
    CHECK(fread(bytes, 1, length, file) == length);
    CHECK(memcmp(bytes, expected, length) == 0);
    CHECK(fgetc(file) == EOF && !ferror(file) && fclose(file) == 0);
}

// Exercise insertion sort and both radix buffer parities. The last few
// records in offset order overlap after a long disjoint prefix.
static void late_overlap(unsigned long pid)
{
    static uint8_t initial[65536], expected[65536];
    for (size_t count = 63; count <= 65; ++count) {
        for (size_t size = 256; size <= sizeof initial; size *= 256) {
            char path[64], backup[64];
            snprintf(path, sizeof path, "overlap-%lu", pid);
            snprintf(backup, sizeof backup, "overlap-%lu-backup", pid);
            FILE *fp = fopen(path, "wbx");
            CHECK(fp && fwrite(initial, 1, size, fp) == size && !fclose(fp));
            mapped_file *file = nullptr;
            CHECK(!mapped_file_open(&file, path, backup));
            mapped_edit_batch batch = {.reuse = true};
            memset(expected, 0, size);
            CHECK(!mapped_edit_batch_add_insert(&batch, 200, "A", 1));
            CHECK(!mapped_edit_batch_add_overwrite(&batch, 196, "abcdefgh", 8));
            for (size_t i = count - 5; i; --i) {
                expected[i] = (uint8_t)i;
                CHECK(!mapped_edit_batch_add_overwrite(&batch, i, &expected[i], 1));
            }
            CHECK(!mapped_edit_batch_add_erase(&batch, 199, 4));
            CHECK(!mapped_edit_batch_add_overwrite(&batch, 198, "XYZ!", 4));
            CHECK(!mapped_edit_batch_add_insert(&batch, 200, "B", 1));
            CHECK(mapped_edit_batch_size(&batch) == count);
            CHECK(!mapped_file_execute_edit_batch(file, &batch));
            // The second overwrite wins at 198. Both inserts survive the erase.
            memcpy(expected + 196, "abXABh", 6);
            check_bytes(path, expected, size - 2);
            check_bytes(backup, expected, size - 2);
            mapped_edit_batch_free(&batch);
            CHECK(!mapped_file_close(file, true) && !remove(path));
        }
    }
}

// A sorted batch and its stable reordering must produce the same shifts.
// Reuse the arena after a rejected batch, then cancel the shift mid-file.
static void disjoint_edits(unsigned long pid)
{
    mapped_edit_batch b = {.reuse = true};
    for (unsigned pass = 0; pass < 2; ++pass) {
        char path[64], backup[64];
        snprintf(path, sizeof path, "disjoint-%lu", pid);
        snprintf(backup, sizeof backup, "disjoint-%lu-backup", pid);
        FILE *fp = fopen(path, "wbx");
        CHECK(fp && fwrite("0123456789", 1, 10, fp) == 10 && !fclose(fp));
        mapped_file *file = nullptr;
        CHECK(!mapped_file_open(&file, path, backup));
        if (pass) CHECK(!mapped_edit_batch_add_insert(&b, 8, "!", 1));
        char payload[] = "AB";
        CHECK(!mapped_edit_batch_add_insert(&b, 1, payload, 2));
        payload[0] = 'C';
        CHECK(!mapped_edit_batch_add_insert(&b, 1, payload, 1));
        CHECK(!mapped_edit_batch_add_erase(&b, 1, 2));
        CHECK(!mapped_edit_batch_add_overwrite(&b, 4, "xy", 2));
        if (!pass) CHECK(!mapped_edit_batch_add_insert(&b, 8, "!", 1));
        CHECK(!mapped_file_execute_edit_batch(file, &b));
        static const uint8_t first[] = "0ABC3xy67!89";
        check_bytes(path, first, sizeof first - 1);
        check_bytes(backup, first, sizeof first - 1);

        CHECK(!mapped_edit_batch_add_insert(&b, 0, "z", 1));
        CHECK(!mapped_edit_batch_add_erase(&b, 11, 2));
        CHECK(mapped_file_execute_edit_batch(file, &b) == MAPPED_FILE_INVALID_ARGUMENT);
        check_bytes(path, first, sizeof first - 1);
        check_bytes(backup, first, sizeof first - 1);

        CHECK(!mapped_edit_batch_add_erase(&b, 1, 3));
        CHECK(!mapped_edit_batch_add_insert(&b, 7, "abc", 3));
        CHECK(!mapped_edit_batch_add_insert(&b, 12, "?", 1));
        CHECK(!mapped_file_execute_edit_batch(file, &b));
        static const uint8_t second[] = "03xyabc67!89?";
        check_bytes(path, second, sizeof second - 1);
        check_bytes(backup, second, sizeof second - 1);
        CHECK(!mapped_file_close(file, true) && !remove(path));
    }
    mapped_edit_batch_free(&b);
}

int main(int argc, char **argv)
{
    bool wide = argc == 2 && !strcmp(argv[1], "wide");
    CHECK(argc == 1 || wide);
    unsigned trials = wide ? 18 : 256;
    unsigned steps = wide ? edits_per_trial : 16;
    unsigned edit_limit = wide ? max_edit : 16;
    unsigned grown = 0, shrunk = 0;
    lock_path = getenv("MFIO_SIGNAL_LOCK_PATH");
    CHECK(lock_path ? !mapped_file_executor_set_lock_path(lock_path) : !mapped_file_executor_set_single_instance());
    mapped_edit_batch batch = {0};

#ifdef _WIN32
    unsigned long pid = GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    if (wide) late_overlap(pid);
    else disjoint_edits(pid);
    for (trial = 0; trial < trials; ++trial) {
        step = 0;
        char original[64], backup[64];
        snprintf(original, sizeof original, "mixed-%lu-%u", pid, trial);
        snprintf(backup, sizeof backup, "mixed-%lu-%u-before", pid, trial);
        // Straddle several common page sizes on both sides of each boundary.
        static const size_t sizes[] = {4095, 4096, 4097, 16383, 16384, 16385,
                                       32767, 32768, 32769, 65535, 65536, 65537};
        size_t initial_length = wide ? sizes[trial % (sizeof sizes / sizeof *sizes)]
                                     : (trial % 16 == 0 ? 0 : next_random() % 129);
        static uint8_t initial[max_initial], expected[capacity], surviving[max_initial];
        random_bytes(initial, initial_length);
        memcpy(surviving, initial, initial_length);
        static bool removed[max_initial];
        memset(removed, 0, initial_length * sizeof *removed);
        static struct { size_t at, count; uint8_t bytes[max_edit]; } inserted[edits_per_trial];
        size_t inserts = 0;
        FILE *file = fopen(original, "wbx");
        CHECK(file && fwrite(initial, 1, initial_length, file) == initial_length && fclose(file) == 0);

        mapped_file *object;
        CHECK(!mapped_file_open(&object, original, backup));
        mapped_edit_batch_clear(&batch);
        for (step = 0; step < steps; ++step) {
            enum edit_kind kind = (enum edit_kind)(next_random() % 3);
            size_t at = next_random() % (initial_length + 1);
            size_t count = next_random() % (edit_limit + 1);
            // Keep inserting into erased spans, but force some net shrinks.
            if (wide && trial % 3 == 1 && kind == insert) count %= 32;
            if (kind != insert && count > initial_length - at) count = initial_length - at;
            uint8_t payload[max_edit];
            random_bytes(payload, count);
            switch (kind) {
            case overwrite:
                memcpy(surviving + at, payload, count);
                CHECK(mapped_edit_batch_add_overwrite(&batch, at, payload, count) == MAPPED_FILE_OK);
                break;
            case insert:
                inserted[inserts].at = at;
                inserted[inserts].count = count;
                memcpy(inserted[inserts++].bytes, payload, count);
                CHECK(mapped_edit_batch_add_insert(&batch, at, payload, count) == MAPPED_FILE_OK);
                break;
            case erase:
                for (size_t j = 0; j < count; ++j) removed[at + j] = true;
                CHECK(mapped_edit_batch_add_erase(&batch, at, count) == MAPPED_FILE_OK);
                break;
            }
        }
        CHECK(mapped_file_execute_edit_batch(object, &batch) == MAPPED_FILE_OK);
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
        if (length < initial_length) ++shrunk;
        if (length > initial_length) ++grown;
        FILE *staged = fopen(backup, "rb");
        bool has_backup = staged != nullptr;
        if (has_backup) {
            CHECK(!fclose(staged));
            check_bytes(backup, expected, length);
        } else CHECK(errno == ENOENT && length == initial_length && !memcmp(expected, initial, length));
        bool remove_backup = trial % 2 == 0;
        CHECK(!mapped_file_close(object, remove_backup));
        if (!remove_backup && has_backup) {
            check_bytes(backup, expected, length);
            CHECK(!remove(backup));
        }
        CHECK(!fopen(backup, "rb") && errno == ENOENT);
        CHECK(remove(original) == 0);
    }
    mapped_edit_batch_free(&batch);
    CHECK(!mapped_file_executor_shutdown());
    CHECK(grown && shrunk);
    printf("PASS %u generated sequences, %u original-offset edits, post-edit backups (%u grew, %u shrank)\n",
           trials, trials * steps, grown, shrunk);
}
