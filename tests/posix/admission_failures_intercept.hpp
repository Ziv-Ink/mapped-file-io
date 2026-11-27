extern "C" void *test_mmap(void *, size_t, int, int, int, off_t);
#define mmap test_mmap
extern "C" int test_ftruncate(int, off_t);
#define ftruncate test_ftruncate
extern "C" int test_munmap(void *, size_t);
#define munmap test_munmap
