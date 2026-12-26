#include "../assets/source_stamp.hpp"

#include <algorithm>
#include <kin/render3d/clip_library3d.hpp>
#include <kin/render3d/model3d.hpp>
#include <map>
#include <mutex>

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

bool same(const Skeleton3D& a, const Skeleton3D& b) {
    const auto pose = [](const JointPose3D& p, const JointPose3D& q) {
        return p.translation == q.translation && p.rotation == q.rotation && p.scale == q.scale;
    };
    return a.parents == b.parents && a.names == b.names && a.root_transform == b.root_transform &&
           a.inverse_bind == b.inverse_bind && std::ranges::equal(a.rest, b.rest, pose);
}

} // namespace

struct ClipLibrary3D::Data {
    struct Loaded {
        Source source;
        std::shared_ptr<const ModelData3D> clips;
    };
    std::vector<Loaded> files;
    struct Fitted {
        Skeleton3D skeleton;
        std::map<std::string, std::unique_ptr<const AnimClip3D>, std::less<>> clips; // null: it does not fit
        std::map<std::string, std::string, std::less<>> problems;
    };
    std::mutex mutex;
    std::vector<std::unique_ptr<Fitted>> fitted;

    std::string stem(const Loaded& file) const {
        return file.clips->clips.size() == 1 ? file.source.file.stem().string() : std::string{};
    }
};

ClipLibrary3D::ClipLibrary3D(std::unique_ptr<Data> data) : _data(std::move(data)) {}
ClipLibrary3D::~ClipLibrary3D() = default;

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

const AnimClip3D* ClipLibrary3D::find(std::string_view name, const Skeleton3D& skeleton, std::string* why) const {
    const std::lock_guard lock{_data->mutex};
    auto at = std::ranges::find_if(_data->fitted, [&](const auto& f) { return same(f->skeleton, skeleton); });
    if (at == _data->fitted.end())
        at = _data->fitted.insert(at, std::make_unique<Data::Fitted>(Data::Fitted{skeleton, {}, {}}));
    Data::Fitted& fitted = **at;
    if (const auto found = fitted.clips.find(name); found != fitted.clips.end()) {
        if (!found->second && why)
            *why = fitted.problems.find(name)->second;
        return found->second.get();
    }
    for (const Data::Loaded& file : _data->files) {
        const auto& clips = file.clips->clips;
        const auto alias = std::ranges::find(file.source.names, name, &std::pair<std::string, std::string>::first);
        auto clip = std::ranges::find(clips, alias != file.source.names.end() ? std::string_view{alias->second} : name,
                                      &AnimClip3D::name);
        if (clip == clips.end() && _data->stem(file) == name)
            clip = clips.begin();
        if (clip == clips.end())
            continue;
        auto made = retarget_clip(*clip, file.clips->skeletons[clip->skeleton], skeleton, file.source.options);
        auto& kept = fitted.clips[std::string{name}];
        if (made) {
            made->name = name; // what an animator's events call it
            kept = std::make_unique<const AnimClip3D>(std::move(*made));
        } else {
            const std::string& problem = fitted.problems[std::string{name}] =
                file.source.file.string() + ": " + diagnostics3d_text(made.diagnostics);
            if (why)
                *why = problem;
        }
        return kept.get();
    }
    if (why)
        *why = "no file of the library has it";
    return nullptr;
}

std::vector<std::string> ClipLibrary3D::names() const {
    std::vector<std::string> out;
    const auto add = [&](const std::string& name) {
        if (!name.empty() && std::ranges::find(out, name) == out.end())
            out.push_back(name);
    };
    for (const Data::Loaded& file : _data->files) {
        for (const auto& alias : file.source.names)
            add(alias.first);
        add(_data->stem(file));
        for (const AnimClip3D& clip : file.clips->clips)
            add(clip.name);
    }
    return out;
}

std::vector<std::filesystem::path> ClipLibrary3D::source_files() const {
    std::vector<std::filesystem::path> out;
    for (const Data::Loaded& file : _data->files)
        out.insert(out.end(), file.clips->source_files.begin(), file.clips->source_files.end());
    return out;
}

} // namespace kin
