#include <cstdint>
// Only the prefix is read before rejecting an incompatible version or size.
struct Header {
    std::uint32_t version, size;
};
extern "C" {
__attribute__((visibility("protected"))) Header mapped_file_io_dispatcher_v1{0, sizeof(Header)};
}
