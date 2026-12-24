#pragma once

// Whether a content file is still the one that was read, without reading it again: its time and size, and the pack it
// is in.

#include <filesystem>
#include <kin/assets/content.hpp>
#include <kin/core/types.hpp>
#include <memory>
#include <optional>

namespace kin::detail {

struct SourceStamp {
    std::optional<std::filesystem::file_time_type> time;
    std::optional<u64> size;
    std::weak_ptr<const ContentPack> pack; // identity only; does not pin archive mappings
    bool operator==(const SourceStamp& other) const {
        return time == other.time && size == other.size && !pack.owner_before(other.pack) &&
               !other.pack.owner_before(pack);
    }
};
inline SourceStamp stamp(const std::filesystem::path& source) {
    const auto pack = content_pack_for(source);
    const auto disk = pack ? pack->file() : source;
    std::error_code error;
    const auto time = std::filesystem::last_write_time(disk, error);
    SourceStamp result;
    if (!error)
        result.time = time;
    result.size = content_file_size(source);
    result.pack = pack;
    return result;
}

} // namespace kin::detail
