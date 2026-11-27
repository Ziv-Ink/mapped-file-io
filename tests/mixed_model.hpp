#pragma once

#include <mapped_file_io.hpp>
#include <algorithm>
#include <string>

// Test oracle in original-file coordinates. Interpret each byte independently
// of the library's edit planner, movement schedule, and write backend.
namespace fixture {
using mapped_file_io::EditKind;
using mapped_file_io::WriteRequest;
inline std::string mixed_model(std::string_view original, std::span<const WriteRequest> requests) {
    auto extent = original.size();
    for (const auto &r : requests)
        if (r.kind == EditKind::overwrite && !r.source.empty())
            extent = std::max(extent, static_cast<std::size_t>(r.file_offset) + r.source.size());
    std::string result;
    for (std::size_t at = 0; at <= extent; ++at) {
        for (const auto &r : requests)
            if (r.kind == EditKind::insert && static_cast<std::size_t>(r.file_offset) == at &&
                !r.source.empty())
                result.append(reinterpret_cast<const char *>(r.source.data()), r.source.size());
        if (at == extent)
            break;
        bool erased = false;
        auto value = at < original.size() ? original[at] : '\0';
        for (const auto &r : requests) {
            if (at < static_cast<std::size_t>(r.file_offset))
                continue;
            const auto index = at - static_cast<std::size_t>(r.file_offset);
            if (r.kind == EditKind::erase && index < r.erase_count)
                erased = true;
            if (r.kind == EditKind::overwrite && index < r.source.size())
                value = static_cast<char>(r.source[index]);
        }
        if (!erased)
            result += value;
    }
    return result;
}
} // namespace fixture
