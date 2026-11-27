extern "C" ssize_t test_pwrite(int, const void *, size_t, off_t);
#define pwrite test_pwrite
extern "C" int test_fsync(int);
#define fsync test_fsync
