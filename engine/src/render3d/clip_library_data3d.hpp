#pragma once

#include <kin/render3d/clip_library3d.hpp>
#include <kin/render3d/model3d.hpp>
#include <map>
#include <mutex>

namespace kin {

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

} // namespace kin
