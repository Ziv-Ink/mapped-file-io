#ifndef MAPPED_TEST_READ_SCOPE_H
#define MAPPED_TEST_READ_SCOPE_H

#if defined(_WIN32)
#define TEST_READ_SCOPE(path, status, ...) MAPPED_READ_SCOPE(path, status, __VA_ARGS__)
#else
#define TEST_READ_SCOPE(path, status, ...) MAPPED_READ_SCOPE(path, status) __VA_ARGS__
#endif

#endif
