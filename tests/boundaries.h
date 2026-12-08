/* Included by read.c to reuse the native thread and fixture helpers. */

typedef struct {
    uint32_t first;
    uint32_t padding;
    uint64_t second;
} atomic_words;

_Static_assert(offsetof(atomic_words, second) == 8 && sizeof(atomic_words) == 16,
               "atomic observation offsets");

static const atomic_words original_words = {0x11111111, 0, UINT64_C(0x2222222222222222)};
static const atomic_words updated_words = {0xeeeeeeee, 0, UINT64_C(0xdddddddddddddddd)};

typedef struct {
    const atomic_words *view;
    event ready;
    event updated;
    event stop;
} atomic_observer;

#if defined(_WIN32)
static DWORD WINAPI observe_atomic_words(void *opaque)
#else
static void *observe_atomic_words(void *opaque)
#endif
{
    atomic_observer *observer = opaque;
    bool saw_first_update = false, saw_second_update = false;
    do {
#if defined(_WIN32)
        const uint32_t first = (uint32_t)InterlockedCompareExchange(
            (volatile LONG *)&observer->view->first, 0, 0);
        const uint64_t second = (uint64_t)InterlockedCompareExchange64(
            (volatile LONG64 *)&observer->view->second, 0, 0);
#else
        const uint32_t first = atomic_load_explicit(
            (const _Atomic(uint32_t) *)&observer->view->first, memory_order_relaxed);
        const uint64_t second = atomic_load_explicit(
            (const _Atomic(uint64_t) *)&observer->view->second, memory_order_relaxed);
#endif
        CHECK(first == original_words.first || first == updated_words.first);
        CHECK(second == original_words.second || second == updated_words.second);
        saw_first_update |= first == updated_words.first;
        saw_second_update |= second == updated_words.second;
        if (saw_first_update && saw_second_update) {
            event_set(&observer->updated);
        }
        event_set(&observer->ready);
    } while (!event_wait(&observer->stop, 0));
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

static void publish_words(const char *path, const atomic_words *words)
{
    CHECK(mapped_atomic_write(path, offsetof(atomic_words, first),
                              (const uint8_t *)&words->first, sizeof(words->first)) == MAPPED_OK);
    CHECK(mapped_atomic_write(path, offsetof(atomic_words, second),
                              (const uint8_t *)&words->second, sizeof(words->second)) == MAPPED_OK);
}

static void test_atomic_publication(void)
{
    char path[80];
    make_file(path, sizeof(path), 0, 0);
    FILE *fixture = fopen(path, "wb");
    CHECK(fixture && fwrite(&original_words, sizeof(original_words), 1, fixture) == 1);
    CHECK(fclose(fixture) == 0);
    atomic_observer observer;
    event_init(&observer.ready);
    event_init(&observer.updated);
    event_init(&observer.stop);
#if defined(_WIN32)
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, share, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, 0, NULL);
    CHECK(mapping);
    observer.view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(atomic_words));
    CHECK(observer.view);
    CHECK(CloseHandle(mapping) && CloseHandle(file));
    thread_handle thread = CreateThread(NULL, 0, observe_atomic_words, &observer, 0, NULL);
    CHECK(thread);
#else
    const int file = open(path, O_RDONLY);
    CHECK(file >= 0);
    observer.view = mmap(NULL, sizeof(atomic_words), PROT_READ, MAP_SHARED, file, 0);
    CHECK(observer.view != MAP_FAILED && close(file) == 0);
    thread_handle thread;
    CHECK(pthread_create(&thread, NULL, observe_atomic_words, &observer) == 0);
#endif
    CHECK(event_wait(&observer.ready, timeout_ms));
    publish_words(path, &updated_words);
    CHECK(event_wait(&observer.updated, timeout_ms));
    for (unsigned i = 0; i < 24; ++i) {
        publish_words(path, i % 2 == 0 ? &original_words : &updated_words);
    }
    event_set(&observer.stop);
#if defined(_WIN32)
    CHECK(WaitForSingleObject(thread, timeout_ms) == WAIT_OBJECT_0 && CloseHandle(thread));
    CHECK(UnmapViewOfFile(observer.view));
#else
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(munmap((void *)observer.view, sizeof(atomic_words)) == 0);
#endif
    event_destroy(&observer.ready);
    event_destroy(&observer.updated);
    event_destroy(&observer.stop);
    check_view(path, (const uint8_t *)&updated_words, sizeof(updated_words));
    CHECK(remove(path) == 0);
}

static const int64_t large_offset = INT64_C(0x100000000) + 8;

static void test_write_boundaries(void)
{
    char original[80], path[96];
    make_file(original, sizeof(original), 0, 1);
    const int length = snprintf(path, sizeof(path), "%s-\xc3\xa9-\xe6\xbc\xa2", original);
    CHECK(length > 0 && (size_t)length < sizeof(path));
#if defined(_WIN32)
    wchar_t source[80], target[96];
    CHECK(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, original, -1, source, 80));
    CHECK(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, target, 96));
    CHECK(MoveFileW(source, target));
    CHECK(SetFileAttributesW(target, FILE_ATTRIBUTE_READONLY));
#else
    CHECK(rename(original, path) == 0 && chmod(path, S_IRUSR) == 0);
#endif
    int calls = 0;
    CHECK(count_read(path, &calls) == MAPPED_OK && calls == 1);
#if defined(_WIN32)
    CHECK(mapped_write_begin(path) == MAPPED_ERR_OPEN);
    CHECK(SetFileAttributesW(target, FILE_ATTRIBUTE_NORMAL));
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE file = CreateFileW(target, GENERIC_READ | GENERIC_WRITE, share, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    DWORD returned;
    CHECK(DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &returned, NULL));
    LARGE_INTEGER extent;
    extent.QuadPart = large_offset + 8;
    CHECK(SetFilePointerEx(file, extent, NULL, FILE_BEGIN) && SetEndOfFile(file) && CloseHandle(file));
#else
    if (geteuid() != 0) {
        CHECK(mapped_write_begin(path) == MAPPED_ERR_OPEN);
    } else {
        puts("Read-only permission denial requires an unprivileged user");
    }
    CHECK(chmod(path, S_IRUSR | S_IWUSR) == 0);
    const int file = open(path, O_RDWR);
    CHECK(file >= 0 && ftruncate(file, (off_t)(large_offset + 8)) == 0 && close(file) == 0);
#endif
    CHECK(mapped_atomic_write(path, large_offset + 1, (const uint8_t *)"X", 1) == MAPPED_OK);
    CHECK(mapped_write_begin(path) == MAPPED_OK);
    CHECK(mapped_write(large_offset + 8, (const uint8_t *)"Y", 1) == MAPPED_OK);
    CHECK(mapped_write_end() == MAPPED_OK);
    mapped_status status;
    TEST_READ_SCOPE(path, status, {
        CHECK(mapped_size == (size_t)large_offset + 9);
        CHECK(mapped_data[0] == 'R' && mapped_data[(size_t)large_offset + 1] == 'X');
        CHECK(mapped_data[(size_t)large_offset + 8] == 'Y');
    });
    CHECK(status == MAPPED_OK);
#if defined(_WIN32)
    CHECK(DeleteFileW(target));
#else
    CHECK(remove(path) == 0);
#endif
}

#if defined(_WIN32) && defined(MAPPED_FILE_IO_TEST_HOOKS)
typedef enum { WRONG_EXCEPTION_TYPE, WRONG_EXCEPTION_ADDRESS, WRONG_EXCEPTION_PARAMETERS } exception_case;

static void raise_unrelated_exception(const uint8_t *data, size_t size, exception_case test)
{
    const DWORD code = test == WRONG_EXCEPTION_TYPE ? EXCEPTION_ACCESS_VIOLATION : EXCEPTION_IN_PAGE_ERROR;
    const ULONG_PTR parameters[] = {
        0, (ULONG_PTR)(test == WRONG_EXCEPTION_ADDRESS ? data + size : data), ERROR_READ_FAULT
    };
    RaiseException(code, 0, test == WRONG_EXCEPTION_PARAMETERS ? 1 : 3, parameters);
    CHECK(false);
}

static void test_exception_filter(exception_case test)
{
    char path[80];
    make_file(path, sizeof(path), 0, 13);
    bool propagated = false;
    __try {
        mapped_status status;
        MAPPED_READ_SCOPE(path, status, {
            raise_unrelated_exception(mapped_data, mapped_size, test);
        });
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        CHECK(GetExceptionCode() ==
              (test == WRONG_EXCEPTION_TYPE ? EXCEPTION_ACCESS_VIOLATION : EXCEPTION_IN_PAGE_ERROR));
        propagated = true;
    }
    CHECK(propagated);
    int calls = 0;
    CHECK(count_read(path, &calls) == MAPPED_OK && calls == 1);
    CHECK(remove(path) == 0);
}

static void test_wrong_exception_type(void) { test_exception_filter(WRONG_EXCEPTION_TYPE); }
static void test_wrong_exception_address(void) { test_exception_filter(WRONG_EXCEPTION_ADDRESS); }
static void test_wrong_exception_parameters(void) { test_exception_filter(WRONG_EXCEPTION_PARAMETERS); }
#endif
