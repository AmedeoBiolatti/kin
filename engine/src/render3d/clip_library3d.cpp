#include "clip_library_data3d.hpp"

#include <algorithm>

namespace kin {
namespace {

bool same(const Skeleton3D& a, const Skeleton3D& b) {
    const auto pose = [](const JointPose3D& p, const JointPose3D& q) {
        return p.translation == q.translation && p.rotation == q.rotation && p.scale == q.scale;
    };
    return a.parents == b.parents && a.names == b.names && a.root_transform == b.root_transform &&
           a.inverse_bind == b.inverse_bind && std::ranges::equal(a.rest, b.rest, pose);
}

} // namespace

ClipLibrary3D::ClipLibrary3D(std::unique_ptr<Data> data) : _data(std::move(data)) {}
ClipLibrary3D::~ClipLibrary3D() = default;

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
