#include "../assets/source_stamp.hpp"
#include "clip_library_data3d.hpp"

#include <algorithm>

namespace kin {

namespace {
// The files that libraries in use have read: a big one takes a tenth of a second.
std::shared_ptr<const ModelData3D> read_shared(const std::filesystem::path& path, std::string& why) {
    struct Entry {
        std::vector<std::pair<std::filesystem::path, detail::SourceStamp>> stamps;
        std::weak_ptr<const ModelData3D> clips;
    };
    static std::mutex mutex;
    static std::map<std::filesystem::path, Entry> read;
    const std::lock_guard lock{mutex};
    std::erase_if(read, [](const auto& entry) { return entry.second.clips.expired(); });
    if (const auto found = read.find(path); found != read.end())
        if (std::ranges::all_of(found->second.stamps,
                                [](const auto& s) { return s.second.time && detail::stamp(s.first) == s.second; }))
            if (auto clips = found->second.clips.lock())
                return clips;
    const detail::SourceStamp before = detail::stamp(path); // one that changes while it is read is read again
    auto made = read_model_clips(path);
    if (!made) {
        why = diagnostics3d_text(made.diagnostics);
        return nullptr;
    }
    auto clips = std::make_shared<const ModelData3D>(std::move(*made));
    Entry entry{{{path, before}}, clips};
    for (const auto& file : clips->source_files)
        if (file != path)
            entry.stamps.emplace_back(file, detail::stamp(file));
    read.insert_or_assign(path, std::move(entry));
    return clips;
}

} // namespace

Result3D<std::shared_ptr<const ClipLibrary3D>> ClipLibrary3D::load(std::vector<Source> sources) {
    using Made = Result3D<std::shared_ptr<const ClipLibrary3D>>;
    auto data = std::make_unique<Data>();
    for (Source& source : sources) {
        source.file = source.file.lexically_normal();
        std::string why;
        auto clips = read_shared(source.file, why);
        if (!clips)
            return Made{std::nullopt, {why}};
        for (const auto& [name, theirs] : source.names)
            if (std::ranges::find(clips->clips, theirs, &AnimClip3D::name) == clips->clips.end()) {
                std::string has;
                for (const AnimClip3D& clip : clips->clips)
                    has += (has.empty() ? "" : ", ") + clip.name;
                return Made{
                    std::nullopt,
                    {source.file.string() + ": no clip '" + theirs + "' to call '" + name + "'; it has " + has}};
            }
        data->files.push_back({std::move(source), std::move(clips)});
    }
    static std::mutex mutex;
    static std::vector<std::weak_ptr<const ClipLibrary3D>> in_use;
    const std::lock_guard lock{mutex};
    std::erase_if(in_use, [](const auto& library) { return library.expired(); });
    for (const auto& other : in_use)
        if (auto library = other.lock();
            library && std::ranges::equal(library->_data->files, data->files, [](const auto& a, const auto& b) {
                return a.clips == b.clips && a.source == b.source;
            }))
            return result3d(std::move(library));
    std::shared_ptr<const ClipLibrary3D> made{new ClipLibrary3D{std::move(data)}};
    in_use.push_back(made);
    return result3d(std::move(made));
}

} // namespace kin
