// Use only the freshly created synthetic fixtures in this directory.
#define MAPPED_FILE_TEST_HOOKS
#include "../mapped_file_io.c"
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)
static unsigned visits, opened_probes;
static bool shared;
static bool change_during_read;
static int change_result;
static bool change_at_commit, fail_before_read;
bool mapped_file_test_fail(const char *point, size_t offset, size_t length)
{
    (void)offset;
    (void)length;
    if (!strcmp(point, "source_probe")) ++opened_probes;
    if (fail_before_read && !strcmp(point, "ready")) return true;
    if (change_at_commit && !strcmp(point, "source_synced")) {
        change_result = chmod("snapshot.bin", 0000);
        change_at_commit = false;
    }
    return false;
}

static mapped_file_status sample(const uint8_t *p, size_t n)
{
    CHECK(n == 8 && p[0] == 'B');
    ++visits;
    if (change_during_read) change_result = chmod("snapshot.bin", 0000);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(sample);
static mapped_file_status read_one(mapped_file *f)
{
    mapped_read_batch r = {0};
    CHECK(!MAPPED_READ_BATCH_ADD_CALLBACK(&r, sample));
    return mapped_file_execute_read_batch(f, &r, 0, 1);
}

static mapped_file_status write_one(mapped_file *f)
{
    mapped_edit_batch e = {0};
    CHECK(!mapped_edit_batch_add_overwrite(&e, 0, "C", 1));
    return mapped_file_execute_edit_batch(f, &e);
}

static void seed(const char *name)
{
    int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "A1234567", 8) == 8 && !close(fd));
}

static mapped_file *warm(void)
{
    seed("snapshot.bin");
    mapped_file *f = nullptr;
    CHECK(!mapped_file_open(&f, "snapshot.bin", "snapshot-stage.bin"));
    opened_probes = 0;
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1) && opened_probes == 1);
    CHECK(!read_one(f) && opened_probes == 1);
    return f;
}

static char first(const char *name)
{
    char bytes[9];
    int fd = open(name, O_RDONLY);
    CHECK(fd >= 0 && read(fd, bytes, 9) == 8 && !memcmp(bytes + 1, "1234567", 7) && !close(fd));
    return bytes[0];
}

static void finish_case(mapped_file *f)
{
    CHECK(!mapped_file_close(f, false) && !unlink("snapshot-stage.bin") && !unlink("snapshot.bin"));
}
enum revoke_point {
    after_warm,
    restore_direct,
    after_read,
    after_many_reads,
    in_callback,
    after_edit,
    after_atomic,
    at_commit
};

static void permissions(const char *label, enum revoke_point when, bool deny_read, bool atomic_write)
{
    mapped_file *f = warm();
    int chmod_result;
    if (when == after_edit || when == after_atomic || when == at_commit) {
        CHECK(!write_one(f));
        change_at_commit = when == at_commit;
        if (when == after_atomic)
            CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1));
        else {
            mapped_edit_batch batch = {0};
            CHECK(!mapped_edit_batch_add_overwrite(&batch, 0, "B", 1));
            CHECK(!mapped_file_execute_edit_batch(f, &batch));
        }
        CHECK(!change_at_commit);
        chmod_result = when == at_commit ? change_result : chmod("snapshot.bin", 0000);
    } else if (when == in_callback) {
        change_during_read = true;
        CHECK(!read_one(f));
        change_during_read = false;
        chmod_result = change_result;
    } else
        chmod_result = chmod("snapshot.bin", deny_read ? 0000 : 0400);

    int fd = open("snapshot.bin", deny_read ? O_RDONLY : O_RDWR);
    if (fd >= 0) {
        CHECK(shared || !geteuid());
        CHECK(!close(fd));
        if (!chmod_result) CHECK(!chmod("snapshot.bin", 0600));
        printf("SKIP %s (fresh open allowed)\n", label);
        finish_case(f);
        return;
    }
    CHECK(!chmod_result && errno == EACCES);
    if (when == after_read) CHECK(!read_one(f));
    if (when == after_many_reads)
        for (int i = 0; i < 8; ++i)
            CHECK(!read_one(f));
    unsigned before = visits;
    opened_probes = 0;
    errno = 0;
    mapped_file_status rc = deny_read      ? read_one(f)
                            : atomic_write ? mapped_file_execute_atomic_overwrite(f, 0, "C", 1)
                                           : write_one(f);
    CHECK(rc == MAPPED_FILE_IO_ERROR && errno == EACCES && visits == before && opened_probes == 1);
    CHECK(!chmod("snapshot.bin", 0600));
    CHECK(first("snapshot.bin") == 'B' && first("snapshot-stage.bin") == 'B');
    if (when == restore_direct) {
        CHECK(!write_one(f) && opened_probes == 2);
    } else {
        CHECK(!read_one(f) && opened_probes == 2);
        CHECK(!write_one(f) && opened_probes == 3);
    }
    CHECK(first("snapshot.bin") == 'C' && first("snapshot-stage.bin") == 'C');
    printf("PASS %s and restore\n", label);
    finish_case(f);
}

static void replacement_after_commit(void)
{
    mapped_file *f = warm();
    CHECK(!write_one(f));
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1));
    CHECK(!rename("snapshot.bin", "snapshot-moved.bin"));
    seed("snapshot.bin");
    unsigned before = visits;
    CHECK(read_one(f) == MAPPED_FILE_REPLACED && visits == before);
    CHECK(write_one(f) == MAPPED_FILE_INVALID_STATE);
    CHECK(first("snapshot.bin") == 'A' && first("snapshot-moved.bin") == 'B' &&
          first("snapshot-stage.bin") == 'B');
    CHECK(!unlink("snapshot-moved.bin"));
    finish_case(f);
    puts("CASE replaced_after_commit PASS");
}

static void replacement_before_write(void)
{
    mapped_file *f = warm();
    CHECK(!rename("snapshot.bin", "snapshot-moved.bin"));
    seed("snapshot.bin");
    // No intervening read to notice the replacement first.
    CHECK(write_one(f) == MAPPED_FILE_REPLACED);
    CHECK(mapped_file_execute_atomic_overwrite(f, 0, "C", 1) == MAPPED_FILE_INVALID_STATE);
    CHECK(first("snapshot.bin") == 'A' && first("snapshot-moved.bin") == 'B' &&
          first("snapshot-stage.bin") == 'B');
    CHECK(!unlink("snapshot-moved.bin"));
    finish_case(f);
    puts("CASE replaced_before_write PASS");
}

static void failed_refresh(void)
{
    mapped_file *f = warm();
    CHECK(f->validation.mode == writable);
    CHECK(!rename("snapshot.bin", "snapshot-moved.bin"));
    CHECK(mapped_file_refresh(f) == MAPPED_FILE_IO_ERROR && errno == ENOENT);
    CHECK(f->validation.mode == attributes);
    CHECK(!rename("snapshot-moved.bin", "snapshot.bin"));
    opened_probes = 0;
    CHECK(!read_one(f) && opened_probes == 1);
    CHECK(!write_one(f) && opened_probes == 2);
    CHECK(first("snapshot.bin") == 'C' && first("snapshot-stage.bin") == 'C');
    finish_case(f);
    puts("CASE failed_refresh PASS");
}

static void missing_path_test(void)
{
    mapped_file *f = warm();
    unsigned before = visits;
    CHECK(!unlink("snapshot.bin"));
    CHECK(read_one(f) == MAPPED_FILE_REPLACED && visits == before);
    CHECK(read_one(f) == MAPPED_FILE_INVALID_STATE && visits == before);
    CHECK(!mapped_file_close(f, false) && first("snapshot-stage.bin") == 'B' &&
          !unlink("snapshot-stage.bin"));
    puts("CASE unlink PASS");
}

static void replaced_locked(void)
{
    mapped_file *f = warm();
    int fd = open("snapshot.bin", O_RDWR);
    struct flock range = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(fd >= 0 && !fcntl(fd, F_OFD_SETLK, &range));
    CHECK(!rename("snapshot.bin", "snapshot-old.bin"));
    seed("snapshot.bin");
    // A probe of the new path must reject the replacement while the old
    // inode is still locked. A regression would otherwise hang the runner.
    unsigned before = visits;
    alarm(10);
    CHECK(read_one(f) == MAPPED_FILE_REPLACED && visits == before);
    alarm(0);
    CHECK(!close(fd));
    CHECK(first("snapshot-old.bin") == 'B' && first("snapshot.bin") == 'A' &&
          first("snapshot-stage.bin") == 'B');
    CHECK(!unlink("snapshot-old.bin"));
    finish_case(f);
    puts("CASE locked_replacement PASS");
}

static void transitions(void)
{
    mapped_file *f = warm();
    CHECK(!mapped_file_refresh(f));
    opened_probes = 0;
    CHECK(!read_one(f) && opened_probes == 0);
    CHECK(!write_one(f) && opened_probes == 1);
    CHECK(first("snapshot.bin") == 'C' && first("snapshot-stage.bin") == 'C');
    puts("CASE refresh_upgrade PASS");
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1));
    for (int i = 0; i < 3; ++i) {
        CHECK(!read_one(f));
        CHECK(!write_one(f));
        CHECK(first("snapshot.bin") == 'C' && first("snapshot-stage.bin") == 'C');
        CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1));
        CHECK(first("snapshot.bin") == 'B' && first("snapshot-stage.bin") == 'B');
    }
    CHECK(!read_one(f));
    CHECK(opened_probes == 1);
    puts("CASE mixed_reuse PASS");

    unsigned before = visits;
    fail_before_read = true;
    CHECK(read_one(f) == MAPPED_FILE_IO_ERROR && visits == before && opened_probes == 1);
    fail_before_read = false;
    CHECK(!read_one(f) && opened_probes == 2);
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1) && opened_probes == 3);
    puts("CASE failed_operation PASS");

    // Simulate individual mismatches even when chmod is ignored by storage.
    opened_probes = 0;
    f->validation.user ^= 1u;
    CHECK(!read_one(f) && opened_probes == 1);
    CHECK(!read_one(f) && opened_probes == 1);
    CHECK(!mapped_file_execute_atomic_overwrite(f, 0, "B", 1) && opened_probes == 2);
    f->validation.group ^= 1u;
    CHECK(!read_one(f) && opened_probes == 3);
    f->validation.seen.changed_at.tv_nsec ^= 1;
    CHECK(!read_one(f) && opened_probes == 4);
    f->validation.seen.owner ^= 1u;
    CHECK(!read_one(f) && opened_probes == 5);
    f->validation.seen.group ^= 1u;
    CHECK(!read_one(f) && opened_probes == 6);
    f->validation.seen.mode ^= 1u;
    CHECK(!read_one(f) && opened_probes == 7);
    f->validation.seen.size ^= 1u;
    CHECK(!read_one(f) && opened_probes == 8);
    f->validation.seen.fraction ^= 1u;
    CHECK(!read_one(f) && opened_probes == 9);
    CHECK(!write_one(f) && opened_probes == 10);
    puts("CASE metadata_mismatches PASS");
    finish_case(f);
}

int main(int argc, char **argv)
{
    shared = argc == 2 && !strcmp(argv[1], "--shared");
    CHECK(shared || argc == 1);
    CHECK(!mapped_file_executor_set_single_instance());
    permissions("read_revoked", after_warm, true, false);
    permissions("restore_write", restore_direct, false, false);
    permissions("write_revoked", after_warm, false, false);
    permissions("write_after_read", after_read, false, false);
    permissions("atomic_revoked", after_warm, false, true);
    permissions("atomic_after_read", after_read, false, true);
    permissions("write_after_many_reads", after_many_reads, false, false);
    permissions("revoke_in_callback", in_callback, true, false);
    permissions("read_revoked_after_edit", after_edit, true, false);
    permissions("read_revoked_after_atomic", after_atomic, true, false);
    permissions("read_revoked_at_commit", at_commit, true, false);
    transitions();
    replacement_after_commit();
    replacement_before_write();
    failed_refresh();
    missing_path_test();
    replaced_locked();
    CHECK(!mapped_file_executor_shutdown());
}
