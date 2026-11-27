extern "C" int test_fsync(int);
#define fsync test_fsync
extern "C" void *test_mmap(void *, size_t, int, int, int, off_t);
#define mmap test_mmap
