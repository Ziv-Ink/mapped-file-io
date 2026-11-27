extern "C" ssize_t intercepted_pread(int, void *, size_t, off_t);
#define pread intercepted_pread
extern "C" ssize_t intercepted_pwrite(int, const void *, size_t, off_t);
#define pwrite intercepted_pwrite
