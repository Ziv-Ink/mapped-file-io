#include "mapped_file_io.h"
#include <stdio.h>

#if BAD_CASE == 5
static mapped_file_status sample(uint8_t *data, size_t size, int *out)
#elif BAD_CASE == 6
static mapped_file_status sample(const uint8_t *data, int size, int *out)
#else
static mapped_file_status sample(const uint8_t *data, size_t size, int *out)
#endif
{
    *out = size ? data[0] : 0;
    return MAPPED_FILE_OK;
}
#if BAD_CASE == 1
MAPPED_READ_DEFINE_CALLBACK(sample, (int, out));
#else
MAPPED_READ_DEFINE_CALLBACK(sample, (int *, out));
#endif

static mapped_file_status many(const uint8_t *data, size_t size,
    int a, int b, int c, int d, int e, int f, int g, int h,
    int i, int j, int k, int l, int m, int n, int o, int p)
{
    (void)data;
    (void)size;
    const int args[] = {a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p};
    for (int index = 0; index < 16; ++index)
        if (args[index] != index + 1) return MAPPED_FILE_INVALID_ARGUMENT;
    return MAPPED_FILE_OK;
}
#if BAD_CASE == 7
MAPPED_READ_DEFINE_CALLBACK(many, (int,a),(int,b),(int,c),(int,d),(int,e),(int,f),(int,g),(int,h),
                         (int,i),(int,j),(int,k),(int,l),(int,m),(int,n),(int,o),(int,p),(int,q));
#else
MAPPED_READ_DEFINE_CALLBACK(many, (int,a),(int,b),(int,c),(int,d),(int,e),(int,f),(int,g),(int,h),
                         (int,i),(int,j),(int,k),(int,l),(int,m),(int,n),(int,o),(int,p));
#endif

#define OPTIONAL_ARGUMENT

#if BAD_CASE == 0
static unsigned empty_visits;

static mapped_file_status bare(const uint8_t *data, size_t size)
{
    if (size != 1 || data[0] != 42 || empty_visits != 0) return MAPPED_FILE_INVALID_ARGUMENT;
    ++empty_visits;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(bare);

static mapped_file_status explicit_empty(const uint8_t *data, size_t size)
{
    if (size != 1 || data[0] != 42 || empty_visits != 1) return MAPPED_FILE_INVALID_ARGUMENT;
    ++empty_visits;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(explicit_empty, );

static mapped_file_status forwarded_empty(const uint8_t *data, size_t size)
{
    if (size != 1 || data[0] != 42 || empty_visits != 2) return MAPPED_FILE_INVALID_ARGUMENT;
    ++empty_visits;
    return MAPPED_FILE_OK;
}
#define DEFINE_FORWARDED(name, ...) MAPPED_READ_DEFINE_CALLBACK(name, __VA_ARGS__)
DEFINE_FORWARDED(forwarded_empty, );
#undef DEFINE_FORWARDED

static mapped_file_status all_empty(const uint8_t *data, size_t size)
{
    if (size != 1 || data[0] != 42 || empty_visits != 3) return MAPPED_FILE_INVALID_ARGUMENT;
    ++empty_visits;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(all_empty, OPTIONAL_ARGUMENT, OPTIONAL_ARGUMENT);

static mapped_file_status optional_arguments(const uint8_t *data, size_t size, int first, int second)
{
    if (size != 1 || data[0] != 42 || empty_visits != 4 || first != 23 || second != 45)
        return MAPPED_FILE_INVALID_ARGUMENT;
    ++empty_visits;
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(optional_arguments, OPTIONAL_ARGUMENT, (int, first),
    OPTIONAL_ARGUMENT, (int, second), OPTIONAL_ARGUMENT);
#elif BAD_CASE == 8
static mapped_file_status zero_extra(const uint8_t *data, size_t size)
{
    return size == 1 && data[0] == 42 ? MAPPED_FILE_OK : MAPPED_FILE_INVALID_ARGUMENT;
}
MAPPED_READ_DEFINE_CALLBACK(zero_extra, OPTIONAL_ARGUMENT, (int, later));
#endif
#undef OPTIONAL_ARGUMENT

int main(void)
{
    mapped_read_batch batch = {0};
#if BAD_CASE != 2 && BAD_CASE != 4
    int result = 0;
#endif
#if BAD_CASE == 2
    return MAPPED_READ_BATCH_ADD_CALLBACK(&batch, sample);
#elif BAD_CASE == 3
    return MAPPED_READ_BATCH_ADD_CALLBACK(&batch, sample, &result, &result);
#elif BAD_CASE == 4
    return MAPPED_READ_BATCH_ADD_CALLBACK(&batch, sample, "abc");
#else
    const char *path = "signatures-fixture.bin";
    FILE *probe = fopen(path, "wb");
    if (!probe || fputc(42, probe) != 42 || fclose(probe)) return 1;
    mapped_file *file = nullptr;
    int index = 16;
    bool failed = mapped_file_executor_set_single_instance() || mapped_file_open(&file, path, "mfio-unused.bak") ||
        MAPPED_READ_BATCH_ADD_CALLBACK(&batch, sample, &result) ||
        MAPPED_READ_BATCH_ADD_CALLBACK(&batch, many, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,index++) ||
        mapped_file_execute_read_batch(file, &batch, 0, 1) || result != 42 || index != 17;
#if BAD_CASE == 0
    failed = failed || MAPPED_READ_BATCH_ADD_CALLBACK(&batch, bare) ||
        MAPPED_READ_BATCH_ADD_CALLBACK(&batch, explicit_empty) ||
        MAPPED_READ_BATCH_ADD_CALLBACK(&batch, forwarded_empty) ||
        MAPPED_READ_BATCH_ADD_CALLBACK(&batch, all_empty) ||
        MAPPED_READ_BATCH_ADD_CALLBACK(&batch, optional_arguments, 23, 45) ||
        mapped_file_execute_read_batch(file, &batch, 0, 1) || empty_visits != 5;
#endif
    mapped_read_batch_free(&batch);
    mapped_file_close(file, true);
    return mapped_file_executor_shutdown() || remove(path) || failed;
#endif
}
