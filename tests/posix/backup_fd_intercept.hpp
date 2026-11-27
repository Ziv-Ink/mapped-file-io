extern "C" int test_fstat(int, struct stat *);
#define fstat test_fstat
extern "C" ssize_t test_pwrite(int, const void *, size_t, off_t);
#define pwrite test_pwrite
extern "C" int test_fsync(int);
#define fsync test_fsync
extern "C" int test_ftruncate(int, off_t);
#define ftruncate test_ftruncate
