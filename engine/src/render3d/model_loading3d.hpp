#pragma once
// A glTF model loaded in two halves (src/render3d/model.cpp): read, on any thread, and uploaded, a texture or a mesh at
// a time, on the renderer's. Renderer3D::load_model does both at once; AssetPreload3D the first on a job.

#include "mesh_build3d.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <future>
#include <kin/assets/texture_file.hpp>
#include <kin/render3d/errors3d.hpp>
#include <kin/render3d/model3d.hpp>
#include <kin/renderer/texture.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace kin {

class Renderer3D;

struct ReadPicture3D {
    TextureImage image; // not valid: `why`
    std::string why;
    u64 bytes() const;
};

// Pictures read ahead of their upload, each once however many models show it.
class PictureStore3D {
public:
    // The picture's file and its number in it (~0: the file itself).
    using Id = std::pair<std::filesystem::path, u32>;
    // Any thread: reads it with `read` unless it is here, was, or is being read (then waits for that).
    void read_ahead(const Id& id, const std::function<ReadPicture3D()>& read);
    // The renderer's thread: the picture, once.
    std::optional<ReadPicture3D> take(const Id& id);
    // What is read and not taken yet.
    u64 bytes() const { return _bytes.load(std::memory_order_relaxed); }

private:
    struct Entry {
        std::shared_future<void> read;
        std::optional<ReadPicture3D> picture;
    };
    std::mutex _mutex;
    std::map<Id, std::shared_ptr<Entry>> _entries; // one taken stays, empty: not read again
    std::atomic<u64> _bytes{0};
};

class ModelLoading3D {
public:
    using TextureResolver =
        std::function<Texture(const std::filesystem::path&, u32, bool, bool, const std::function<Texture()>&)>;
    using MeshUploader = std::function<Result3D<Mesh3D>(const MeshData3D&, std::optional<MeshBuild3D>)>;
    struct Ahead {
        PictureStore3D& pictures;
        MeshOptions3D options;
        MeshBuildInputs3D inputs;
    };

    virtual ~ModelLoading3D() = default;
    // Reads and checks it whole; false with `error`. With `ahead`, also what its upload would else work out: its
    // pictures decoded and its meshes built.
    virtual bool read(std::string& error, const Ahead* ahead = nullptr) = 0;
    // The next of its textures, then its meshes; true when it is done or failed (`error`).
    virtual bool upload_next(std::string& error, const MeshUploader& upload, PictureStore3D* pictures = nullptr) = 0;
    // Once done: the model (not valid if it failed).
    virtual Model3D take() = 0;
    // How much of the upload is done, 0 to 1.
    virtual f32 uploaded() const = 0;
};
std::unique_ptr<ModelLoading3D> make_model_loading3d(Renderer3D& renderer, std::filesystem::path path,
                                                     ModelLoading3D::TextureResolver resolver);

// In the log: `model` had none of the lightmap layouts of the bake its scene names.
void tell_lightmap_layout_missed(const std::filesystem::path& model);

} // namespace kin
