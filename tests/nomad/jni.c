#include "mapped_file_io.h"
#include <jni.h>
#include <android/log.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdlib.h>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "MFIOStageC23", __VA_ARGS__)
#define CHECK(x)                                                                                       \
    do {                                                                                               \
        if (!(x)) {                                                                                    \
            LOG("FAIL " SIDE " pid=%d line=%d err=%d %s", getpid(), __LINE__, errno, #x);              \
            return __LINE__;                                                                           \
        }                                                                                              \
    } while (0)
extern int run_peer(const char *prefix, bool owner, const char *guard);
extern unsigned mfio_test_read_maps;
static char mfio_private_lock[512];
extern const char *mfio_test_interrupt_source;
static char source[512], busy[512], start[512], ack[512], backup[512];
static int mode;
static char shared[512], both_backup[512];
static bool intact(const char *path, char first) {
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    char byte = 0;
    bool valid = !fstat(fd, &st) && st.st_size == 4096 && read(fd, &byte, 1) == 1 && byte == first;
    return !close(fd) && valid;
}
static mapped_file_status read_one(const uint8_t *p, size_t n, unsigned i, uint8_t *result) {
    *result = 0;
    if (mode == 1 && !n)
        return MAPPED_FILE_OK;
    if (n != 4096)
        return MAPPED_FILE_INVALID_ARGUMENT;
    if (mode == 1 && i == 1) {
        if (truncate(source, 0))
            return MAPPED_FILE_IO_ERROR;
        *result = *(volatile const uint8_t *)p;
        return MAPPED_FILE_IO_ERROR;
    }
    if (mode >= 2 && !i) {
        int fd = open(busy, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0)
            return MAPPED_FILE_IO_ERROR;
        close(fd);
        if (SIDE[0] == 'A' && mode == 2) {
            fd = open(ack, O_CREAT | O_WRONLY, 0600);
            if (fd >= 0)
                close(fd);
        }
        usleep(30000);
        unlink(busy);
    }
    if (!mode)
        *result = p[0];
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(read_one, (unsigned, i), (uint8_t *, result));
static mapped_file_status read_four(mapped_file *file, uint8_t out[4], size_t retries)
{
    mapped_read_batch reads = {0};
    for (unsigned i = 0; i < 4; ++i) {
        mapped_file_status status = MAPPED_READ_BATCH_ADD_CALLBACK(&reads, read_one, i, &out[i]);
        if (status) {
            mapped_read_batch_free(&reads);
            return status;
        }
    }
    return mapped_file_execute_read_batch(file, &reads, retries, 4);
}

static int exercise(void) {
#ifdef MFIO_SINGLE
    CHECK(!mapped_file_executor_set_single_instance());
#else
    CHECK(!mapped_file_executor_set_lock_path(mfio_private_lock));
#endif
    struct sigaction before, after;
    CHECK(!sigaction(SIGBUS, nullptr, &before));
    Dl_info di = {};
    dladdr((void *)before.sa_sigaction, &di);
    LOG("handler " SIDE " %p %s flags=%x", (void *)before.sa_sigaction,
        di.dli_fname ? di.dli_fname : "system", (unsigned)before.sa_flags);
    int fd = open(source, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 4096) && !close(fd));
    mapped_file *file;
    mapped_edit_batch edits = {0};
    CHECK(!mapped_file_open(&file, source, backup));


    uint8_t out[4] = {};
    fd = open(backup, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, "keep", 4) == 4 && !close(fd));
    unsigned before_maps = mfio_test_read_maps;
    for (unsigned pass = 0; pass < 5; ++pass)
        CHECK(!read_four(file, out, 0) && !out[0] && !out[3]);
    CHECK(mfio_test_read_maps == before_maps + 1);
    char held[4];
    fd = open(backup, O_RDONLY);
    CHECK(fd >= 0 && read(fd, held, 4) == 4 && !memcmp(held, "keep", 4) && !close(fd));
    LOG("REUSE " SIDE " pid=%d reads=5 maps=1", getpid());

    CHECK(!mapped_edit_batch_add_insert(&edits, 0, "M", 1));
    CHECK(!mapped_edit_batch_add_erase(&edits, 0, 1));
    CHECK(!mapped_file_execute_edit_batch(file, &edits) && intact(source, 'M') && intact(backup, 'M'));
    CHECK(!mapped_edit_batch_add_overwrite(&edits, 0, "Z", 1));
    CHECK(!mapped_file_execute_edit_batch(file, &edits) && intact(source, 'Z') && intact(backup, 'Z'));
    CHECK(!mapped_file_execute_atomic_overwrite(file, 1, "A", 1));
    CHECK(!read_four(file, out, 0) && out[0] == 'Z' && mfio_test_read_maps == before_maps + 1);
    CHECK(!mapped_edit_batch_add_overwrite(&edits, 0, "J", 1));
    mfio_test_interrupt_source = source;
    CHECK(mapped_file_execute_edit_batch(file, &edits) == MAPPED_FILE_WRITE_UNCONFIRMED);
    CHECK(!mfio_test_interrupt_source && intact(backup, 'J'));
    CHECK(read_four(file, out, 1) == MAPPED_FILE_INVALID_STATE);
    CHECK(!mapped_file_close(file, true) && intact(backup, 'J'));
    CHECK(!rename(backup, source));
    CHECK(!mapped_file_open(&file, source, backup));
    // Put an existing file at the backup path. The read can fault and replay
    // successfully without acquiring or removing this file.
    fd = open(backup, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "Z", 1) == 1 && !ftruncate(fd, 4096) && !close(fd));
    mode = 1;
    CHECK(!read_four(file, out, 1));
    CHECK(!out[0] && !out[1] && !out[2] && !out[3] && intact(backup, 'Z'));
    CHECK(!rename(backup, source) && !mapped_file_refresh(file));
    mode = 0;
    CHECK(!read_four(file, out, 0) && out[1] == 'Z');
    CHECK(!sigaction(SIGBUS, nullptr, &after) && before.sa_sigaction == after.sa_sigaction);
    LOG("SINGLE PASS " SIDE " pid=%d lazy reads persistent edit atomic fault recovery",
        getpid());
    mapped_file_close(file, true);
#ifndef MFIO_SINGLE
    CHECK(!mapped_file_open(&file, source, backup));
    mode = 2;
    if (SIDE[0] == 'A') {
        fd = open(shared, O_CREAT | O_EXCL | O_RDWR, 0600);
        CHECK(fd >= 0 && !ftruncate(fd, 4096) && !close(fd));
    }
    if (SIDE[0] == 'B') {
        fd = open(start, O_CREAT | O_WRONLY, 0600);
        CHECK(fd >= 0 && !close(fd));
    }
    const char *wait_path = SIDE[0] == 'A' ? start : ack;
    for (int i = 0; i < 6000 && access(wait_path, F_OK); i++)
        usleep(50000);
    CHECK(!access(wait_path, F_OK));
    LOG("PAIR BEGIN " SIDE " pid=%d", getpid());
    /* The peer can own the temporary handler between our scopes. */
    for (int i = 0; i < 40; i++)
        CHECK(!read_four(file, out, 0));
    mapped_file_close(file, true);
    CHECK(!mapped_file_open(&file, shared, both_backup));
    CHECK(access(backup, F_OK) && errno == ENOENT);
    mode = 3;
    for (int i = 0; i < 40; i++)
        CHECK(!read_four(file, out, 0));
    mapped_file_close(file, true);
    int rc = run_peer(shared, SIDE[0] == 'A', mfio_private_lock);
    LOG("FAULTS " SIDE " pid=%d rc=%d read+edit waiting-reader+writer restore refresh", getpid(), rc);
    CHECK(!rc);
    if (SIDE[0] == 'A')
        CHECK(!unlink(start) && !unlink(ack) && !unlink(shared));
    LOG("PAIR PASS " SIDE " pid=%d separate=40 same=40", getpid());
#endif
    mapped_edit_batch_free(&edits);
    CHECK(!mapped_file_executor_shutdown());
    CHECK(!unlink(source));
    return 0;
}
JNIEXPORT jstring JNICALL FUNCTION(JNIEnv *env, jobject self, jstring dir) {
    (void)self;
    const char *root = (*env)->GetStringUTFChars(env, dir, nullptr);
    if (!root)
        return nullptr;
    snprintf(mfio_private_lock, sizeof mfio_private_lock, "%s/mfiostagec23.lock", root);
    snprintf(both_backup, sizeof both_backup, "%s/mfiostagec23-%d.shared.bak", root, getpid());
    snprintf(shared, sizeof shared, "%s/mfiostagec23-%d.shared", root, getpid());
    snprintf(source, sizeof source, "%s/mfiostagec23-%d-" SIDE, root, getpid());
    snprintf(backup, sizeof backup, "%s/mfiostagec23-%d-" SIDE ".bak", root, getpid());
    snprintf(busy, sizeof busy, "%s/mfiostagec23-%d.busy", root, getpid());
    snprintf(start, sizeof start, "%s/mfiostagec23-%d.start", root, getpid());
    snprintf(ack, sizeof ack, "%s/mfiostagec23-%d.ack", root, getpid());
    (*env)->ReleaseStringUTFChars(env, dir, root);
    LOG("DIRECT " SIDE " source=%s backup=%s shared=%s", source, backup, both_backup);
    int rc = exercise();
    char result[128];
    snprintf(result, sizeof result, SIDE " STAGEC23 pid=%d rc=%d", getpid(), rc);
    return (*env)->NewStringUTF(env, result);
}
