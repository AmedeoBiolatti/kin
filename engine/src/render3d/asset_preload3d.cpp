#include "model_loading3d.hpp"

#include <algorithm>
#include <chrono>
#include <kin/platform/log.hpp>
#include <kin/render3d/asset_preload3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>

namespace kin {
namespace {
// Read and not on the GPU yet: past this much, reading waits for the uploads.
constexpr u64 most_ahead_bytes = 512ull << 20;
} // namespace

struct AssetPreload3D::Impl {
    enum class State { Waiting, Reading, Uploading, Done, Failed };
    struct Read {
        std::shared_ptr<ModelLoading3D> model;
        std::string error; // why there is none
    };
    struct Item {
        std::filesystem::path path; // resolved
        MeshOptions3D options;
        State state = State::Waiting;
        Job<Read> job;
        std::shared_ptr<ModelLoading3D> model;
        bool layout_missed = false;
        AssetHandle<Model3D> handle;
    };
    Assets3D& assets;
    JobSystem& jobs;
    // (Shared with the jobs, which may outlive this by the file they are reading.)
    std::shared_ptr<PictureStore3D> pictures = std::make_shared<PictureStore3D>();
    std::shared_ptr<const LightmapLayouts3D> layouts;
    std::vector<std::unique_ptr<Item>> items;
    std::size_t first_open = 0; // all before it are loaded or failed
    std::size_t ended = 0;
    std::vector<std::string> errors;

    void end(Item& item, State state) {
        item.state = state;
        item.model.reset();
        ++ended;
    }
    void fail(Item& item, const std::string& why) {
        errors.push_back(item.path.string() + ": " + why);
        KIN_LOG_WARN_F("render", "3D: model not loaded",
                       (LogFields{{.name = "path", .value = item.path.string()}, {.name = "reason", .value = why}}));
        end(item, State::Failed);
    }
    void start(Item& item) {
        Renderer3D& renderer = assets.renderer();
        std::shared_ptr<ModelLoading3D> model =
            make_model_loading3d(renderer, item.path,
                                 [&assets = assets](const std::filesystem::path& source, u32 embedded, bool nearest,
                                                    bool srgb, const std::function<Texture()>& load) {
                                     return assets.share_texture(source, embedded, nearest, srgb, load);
                                 });
        MeshBuildInputs3D inputs = renderer.mesh_build_inputs();
        inputs.jobs = nullptr; // (it is on one)
        inputs.lightmap_layouts = layouts;
        item.job = jobs.run([model = std::move(model), options = item.options, inputs = std::move(inputs),
                             pictures = pictures]() mutable -> Read {
            const ModelLoading3D::Ahead ahead{*pictures, options, inputs};
            std::string error;
            if (!model->read(error, &ahead))
                return {nullptr, error.empty() ? "model load failed" : std::move(error)};
            return {std::move(model), {}};
        });
        item.state = State::Reading;
    }
    // One texture or mesh of it; its end if that was the last.
    void upload(Item& item) {
        Renderer3D& renderer = assets.renderer();
        const auto upload = [&](const MeshData3D& data, std::optional<MeshBuild3D> build) {
            item.layout_missed = item.layout_missed || (build && build->layout_missed);
            auto mesh = build ? renderer.upload_built_mesh(data, std::move(*build))
                              : renderer.upload_validated_mesh(data, item.options);
            return result3d(std::move(mesh), renderer._errors);
        };
        std::string error;
        if (!item.model->upload_next(error, upload, pictures.get()))
            return;
        Model3D model = item.model->take();
        if (!model.valid())
            return fail(item, error);
        if (item.layout_missed)
            tell_lightmap_layout_missed(item.path);
        item.handle = assets.adopt_model(item.path, item.options, std::move(model));
        end(item, State::Done);
    }
};

void tell_lightmap_layout_missed(const std::filesystem::path& model) {
    KIN_LOG_WARN_F("render",
                   "3D: a model is not the one the scene's lighting was baked with (changed since, or added): its "
                   "lightmap may be in the wrong places: bake it again",
                   (LogFields{{.name = "model", .value = model.string()}}));
}

AssetPreload3D::AssetPreload3D(Assets3D& assets, JobSystem& jobs) : _impl(new Impl{assets, jobs}) {}
AssetPreload3D::~AssetPreload3D() {
    for (const auto& item : _impl->items)
        item->job.cancel();
    // One that is reading may use the renderer's bake cache, which can go once this has.
    for (const auto& item : _impl->items)
        if (item->state == Impl::State::Reading)
            item->job.wait();
}

void AssetPreload3D::set_lightmap_layouts(std::shared_ptr<const LightmapLayouts3D> layouts) {
    _impl->layouts = std::move(layouts);
}

void AssetPreload3D::add(const std::filesystem::path& path, const MeshOptions3D& options) {
    auto item = std::make_unique<Impl::Item>();
    item->path = (_impl->assets.root() / path).lexically_normal();
    item->options = options;
    if (std::ranges::any_of(_impl->items,
                            [&](const auto& other) { return other->path == item->path && other->options == options; }))
        return;
    _impl->items.push_back(std::move(item));
}

bool AssetPreload3D::pump(f32 budget_ms) {
    Impl& d = *_impl;
    const auto start = std::chrono::steady_clock::now();
    const auto spent = [&] {
        return std::chrono::duration<f32, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    const bool threads = d.jobs.worker_count() > 0;
    if (!threads)
        d.jobs.pump();
    // As many read at once as there are workers, in order, while what they read ahead leaves room.
    std::size_t reading = 0;
    for (std::size_t i = d.first_open; i < d.items.size(); ++i) {
        Impl::Item& item = *d.items[i];
        if (item.state == Impl::State::Waiting) {
            if (AssetHandle<Model3D> known = d.assets.known_model(item.path, item.options)) {
                item.handle = std::move(known);
                d.end(item, Impl::State::Done);
            } else if (!d.assets.renderer().available()) {
                // Without 3D: the model as load_model has it then, a CPU one.
                const auto model = d.assets.load_model(item.path, item.options);
                if (model) {
                    item.handle = *model;
                    d.end(item, Impl::State::Done);
                } else {
                    d.fail(item, diagnostics3d_text(model.diagnostics));
                }
                if (spent() >= budget_ms)
                    break;
            } else if (reading < static_cast<std::size_t>(std::max(d.jobs.worker_count(), 1)) &&
                       d.pictures->bytes() < most_ahead_bytes) {
                d.start(item);
            } else {
                break;
            }
        }
        if (item.state == Impl::State::Reading) {
            if (item.job.ready()) {
                Impl::Read read;
                try {
                    read = std::move(item.job.get());
                } catch (const std::exception& e) {
                    read.error = e.what();
                }
                item.job = {};
                if (read.model) {
                    item.model = std::move(read.model);
                    item.state = Impl::State::Uploading;
                } else {
                    d.fail(item, read.error);
                }
            } else {
                ++reading;
            }
        }
    }
    // What is read goes to the GPU, whichever is ready first, until the time is up (one thing at least).
    for (std::size_t i = d.first_open; i < d.items.size(); ++i) {
        Impl::Item& item = *d.items[i];
        while (item.state == Impl::State::Uploading) {
            d.upload(item);
            if (spent() >= budget_ms)
                break;
        }
        if (spent() >= budget_ms)
            break;
    }
    while (d.first_open < d.items.size() && d.items[d.first_open]->state >= Impl::State::Done)
        ++d.first_open;
    return done();
}

bool AssetPreload3D::done() const {
    return _impl->ended == _impl->items.size();
}
f32 AssetPreload3D::progress() const {
    if (_impl->items.empty())
        return 1.0f;
    f32 sum = static_cast<f32>(_impl->ended);
    for (std::size_t i = _impl->first_open; i < _impl->items.size(); ++i)
        if (const Impl::Item& item = *_impl->items[i]; item.state == Impl::State::Uploading)
            sum += 0.5f + 0.5f * item.model->uploaded();
    return std::min(sum / static_cast<f32>(_impl->items.size()), 1.0f);
}
const std::vector<std::string>& AssetPreload3D::errors() const {
    return _impl->errors;
}
std::vector<AssetHandle<Model3D>> AssetPreload3D::models() const {
    std::vector<AssetHandle<Model3D>> out;
    for (const auto& item : _impl->items)
        if (item->state == Impl::State::Done)
            out.push_back(item->handle);
    return out;
}

} // namespace kin
