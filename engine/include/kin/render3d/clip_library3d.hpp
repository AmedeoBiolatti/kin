#pragma once

// The animations of other files, for every skeleton that can play them (kin's experimental 3D): one set of clips for a
// cast of characters with rigs of their own (kin/render3d/retarget3d.hpp carries them over).
//
//     auto moves = kin::ClipLibrary3D::load({{.file = "content/animations/locomotion.glb"},
//                                            {.file = "content/animations/Waving.glb"}});
//     if (!moves) return report(diagnostics3d_text(moves.diagnostics));
//     animator.library = *moves; // kin::Animator3D: its states, blends, layers and actions find these clips by name
//     animator.clip = "Waving";
//
// A .kinanimator does the same with "clips" (docs/rendering_3d.md, Clips from other files).

#include <filesystem>
#include <kin/render3d/retarget3d.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kin {

class ClipLibrary3D {
public:
    struct Source {
        std::filesystem::path file; // a glTF; with or without a mesh
        // More names for its clips: {the name to ask for, the clip's}. A file's only clip also goes by the file's name
        // ("Waving" of Waving.glb), as Mixamo calls every clip "mixamo.com".
        std::vector<std::pair<std::string, std::string>> names{};
        RetargetOptions3D options{};
        friend bool operator==(const Source&, const Source&) = default;
    };
    // Fails when a file can't be read or has no animation of joints. Cheap when it was done before: the same files,
    // unchanged, give the library that is in use for them, and a file that another library has read is shared with it.
    static Result3D<std::shared_ptr<const ClipLibrary3D>> load(std::vector<Source> sources);

    // The clip called `name` of the first file that has one, as `skeleton` plays it: fitted when it is first asked for,
    // and kept with the library, for every character whose skeleton is the same. Null when no file has it or it does
    // not fit, and `why` tells which. From any thread; the clip lives as long as the library.
    const AnimClip3D* find(std::string_view name, const Skeleton3D& skeleton, std::string* why = nullptr) const;
    // Every name find() knows, in the files' order.
    std::vector<std::string> names() const;
    // The files it was made of, and those their buffers are in: what to watch for changes.
    std::vector<std::filesystem::path> source_files() const;

    ~ClipLibrary3D();

private:
    struct Data;
    explicit ClipLibrary3D(std::unique_ptr<Data> data);
    std::unique_ptr<Data> _data;
};

} // namespace kin
