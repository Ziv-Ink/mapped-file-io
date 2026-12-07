#ifndef MAPPED_FILE_IO_TEST_HOOKS_H
#define MAPPED_FILE_IO_TEST_HOOKS_H

typedef enum {
    TEST_MAP,
    TEST_UNMAP,
    TEST_LOCK,
    TEST_UNLOCK,
    TEST_BEFORE_READ_PIN,
    TEST_READ_RETRY,
    TEST_WRITER_WAITING,
    TEST_RESERVE_FILE,
    TEST_EVICT_FILE,
    TEST_TRANSFER,
    TEST_RESIZE,
    TEST_ATOMIC_STORE,
    TEST_FLUSH_VIEW,
    TEST_FLUSH_FILE,
    TEST_DISCOVER,
    TEST_LISTENER_START,
    TEST_LISTENER_WAIT,
    TEST_LISTENER_RESET,
    TEST_DISPATCHER_BIND,
    TEST_DISPATCHER_CONNECTED,
    TEST_DISPATCHER_SENT,
    TEST_BEFORE_PEER_CHECK
} mapped_test_point;

/* Zero passes through. A negative value fails the operation. For positioned
 * I/O a positive value limits this attempt to that many bytes. */
int mapped_test_hook(mapped_test_point point, const void *address, size_t size);

#if defined(_WIN32)
int mapped_test_guarded_call(const uint8_t *data, size_t size, mapped_read_callback callback, void *args);
#endif

#endif
