#include "probes.hpp"
namespace mapped_file_io::testing {
bool has_cached_view(int fd) {
    auto lease = FilePool::shared().acquire(fd, FileAccess::read);
    if (!lease)
        throw std::system_error(lease.error());
    auto &state = lease->cached_state();
    const std::lock_guard guard(state.mutex);
    return bool(state.view);
}
} // namespace mapped_file_io::testing
