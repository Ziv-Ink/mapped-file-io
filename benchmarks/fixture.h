// Deterministic test records. The first four bytes identify the record
// and generation even when a mixed edit only uses those four bytes.
#ifndef MFIO_BENCH_FIXTURE_H
#define MFIO_BENCH_FIXTURE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

enum { width = 32 };
typedef struct { uint8_t bytes[width]; } record32;

static void make_records(uint8_t *dst, size_t bytes, unsigned generation)
{
    // Callers use multiples of 32, fewer than 2^24 records and <256 generations.
    REQUIRE(bytes % width == 0 && bytes / width < (1u << 24) && generation < 256);
    uint32_t state = 0x7a853ce1u ^ (generation << 24);
    for (size_t pos = 0; pos < bytes; pos += width) {
        uint32_t id = (generation << 24) | (uint32_t)(pos / width);
        for (unsigned j = 0; j < width; j += 4) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            uint32_t word = j ? state : id;
            for (unsigned k = 0; k < 4; ++k)
                dst[pos+j+k] = (uint8_t)(word >> (8*k));
        }
    }
}

static bool same_records(const record32 *actual, const record32 *expected, size_t count)
{
    return !memcmp(actual, expected, count * sizeof *expected);
}

static mapped_file_status copy_block(const uint8_t *p, size_t n, size_t at, record32 *dst)
{
    if (n < width || at > n - width) return MAPPED_FILE_INVALID_ARGUMENT;
    memcpy(dst->bytes, p + at, width);
    return MAPPED_FILE_OK;
}
MAPPED_READ_DEFINE_CALLBACK(copy_block, (size_t, at), (record32 *, dst));
#endif
