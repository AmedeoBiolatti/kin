#include <kin/assets/asset_manager.hpp>
#include <kin/anim/skeleton2d.hpp>
#include <kin/assets/content.hpp>
#include <kin/l10n/localization.hpp>
#include <sstream>

#if KIN_ENABLE_AUDIO
#include <kin/audio/audio_catalog.hpp>
#endif
#include <kin/dialogue/dialogue.hpp>
#include <kin/particles/particle_catalog.hpp>
#include <kin/platform/input.hpp>
#include <kin/platform/log.hpp>
#include <kin/prefab/prefab_asset.hpp>
#include <kin/runtime/game_info.hpp>
#include <kin/scene/scene_asset.hpp>
#include <kin/tilemap/tilemap.hpp>

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace kin {

void register_animation_asset_loaders(AssetManager& assets);

#if KIN_ENABLE_AUDIO
void register_audio_catalog_loader(AssetManager& assets) {
    assets.register_loader<AudioCatalog>([](const std::filesystem::path& path) {
        return load_audio_catalog(path);
    });
}
#endif

namespace {

std::string normalized_relative_path(const std::filesystem::path& path) {
    return path.generic_string();
}

std::string lowercase_extension(std::filesystem::path path) {
    std::string ext = path.extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return ext;
}

AssetStatus status_for_path(const std::filesystem::path& path) {
    return content_file_exists(path) ? AssetStatus::Discovered : AssetStatus::Missing;
}

} // namespace

AssetType infer_asset_type(const std::filesystem::path& path) {
    const std::string ext = lowercase_extension(path);
    if (ext == ".kinskel")
        return AssetType::Skeleton2D;
    // What load_image reads, and the compressed textures (texture_file.hpp).
    if (ext == ".bmp" || ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" || ext == ".qoi" ||
        ext == ".gif" || ext == ".ktx2" || ext == ".dds") {
        return AssetType::Image;
    }
    if (ext == ".kinanim" || ext == ".kinanim2") {
        return AssetType::Animation;
    }
    if (ext == ".kinanimsm") {
        return AssetType::AnimationStateMachine;
    }
    if (ext == ".kininfo") {
        return AssetType::GameInfo;
    }
    if (ext == ".kininput") {
        return AssetType::InputMap;
    }
    if (ext == ".kinparticles") {
        return AssetType::Particles;
    }
    if (ext == ".lua" || ext == ".kinlua") {
        return AssetType::Script;
    }
    if (ext == ".kinsprites") {
        return AssetType::SpriteCatalog;
    }
    if (ext == ".kinaudio") {
        return AssetType::AudioCatalog;
    }
    if (ext == ".kintilemap") {
        return AssetType::TileMap;
    }
    if (ext == ".kintileset") {
        return AssetType::TileSet;
    }
    if (ext == ".kindialogue") {
        return AssetType::Dialogue;
    }
    if (ext == ".kinprefab") {
        return AssetType::Prefab;
    }
    if (ext == ".kinscene") {
        return AssetType::Scene;
    }
    if (ext == ".wav" || ext == ".ogg" || ext == ".mp3" || ext == ".flac") {
        return AssetType::Audio;
    }
    if (ext == ".ttf" || ext == ".otf") {
        return AssetType::Font;
    }
    if (ext == ".glb" || ext == ".gltf") {
        return AssetType::Model;
    }
    if (ext == ".svg") {
        return AssetType::Shape;
    }
    if (ext == ".glsl" || ext == ".spv") {
        return AssetType::Shader;
    }
    if (ext == ".cube") {
        return AssetType::ColorLut;
    }
    if (ext == ".kinui") {
        return AssetType::UiScreen;
    }
    if (ext == ".kintheme") {
        return AssetType::UiTheme;
    }
    if (ext == ".kinanimator") {
        return AssetType::Animator3D;
    }
    if (ext == ".kincollider") {
        return AssetType::Collider3D;
    }
    if (ext == ".kinmaterials") {
        return AssetType::Materials3D;
    }
    return AssetType::Unknown;
}

AssetManager::AssetManager(std::filesystem::path root)
    : _root(std::move(root)) {
    KIN_LOG_INFO_F("asset",
                   "asset manager created",
                   (LogFields{{.name = "root", .value = _root.string()}}));
    register_default_asset_loaders(*this);
}

void AssetManager::clear() {
    const std::size_t asset_count = _assets.size();
    for (auto& [key, asset] : _assets) {
        asset->clear_loaded();
    }
    _assets.clear();
    _dependencies.clear();
    _loaded_paths.clear();
    for (auto& [path, metadata] : _metadata) {
        metadata.status = status_for_path(resolve(path));
    }
    KIN_LOG_DEBUG_F("asset",
                    "asset manager cleared",
                    (LogFields{{.name = "count", .value = std::to_string(asset_count)}}));
}

void AssetManager::unload(std::string_view relative_path) {
    const std::string suffix = ":" + localized_path(relative_path);
    std::vector<std::string> keys;
    for (const auto& [key, asset] : _assets) {
        if (key.ends_with(suffix)) {
            keys.push_back(key);
        }
    }
    erase_entries(keys);

    const std::string path{relative_path};
    refresh_metadata_status({path});
    KIN_LOG_DEBUG_F("asset",
                    "asset unloaded",
                    (LogFields{
                        {.name = "path", .value = path},
                        {.name = "count", .value = std::to_string(keys.size())},
                    }));
}

void AssetManager::set_dependencies(std::string key, std::vector<std::string> dependencies) {
    if (dependencies.empty()) {
        _dependencies.erase(key);
    } else {
        _dependencies[std::move(key)] = std::move(dependencies);
    }
}

const std::vector<std::string>* AssetManager::dependencies(std::string_view key) const {
    const auto found = _dependencies.find(std::string{key});
    return found == _dependencies.end() ? nullptr : &found->second;
}

std::size_t AssetManager::unload_unused() {
    const Retainers retained = retainers();
    std::vector<std::string> unused;
    for (const auto& [key, storage] : _assets) {
        if (!retained.contains(key)) {
            unused.push_back(key);
        }
    }
    erase_entries(unused);
    return unused.size();
}

void AssetManager::erase_entries(const std::vector<std::string>& keys) {
    std::vector<std::string> paths;
    for (const std::string& key : keys) {
        const auto asset = _assets.find(key);
        if (asset == _assets.end()) {
            continue;
        }
        asset->second->clear_loaded();
        if (const auto path = _loaded_paths.find(key); path != _loaded_paths.end()) {
            paths.push_back(path->second);
            _loaded_paths.erase(path);
        }
        _dependencies.erase(key);
        _assets.erase(asset);
    }
    refresh_metadata_status(paths);
}

void AssetManager::refresh_metadata_status(const std::vector<std::string>& paths) {
    if (paths.empty()) {
        return;
    }
    // Metadata is per path, cache entries per type and path: releasing one
    // interpretation of a file must not hide another that is still cached.
    std::unordered_set<std::string_view> cached;
    for (const auto& [key, path] : _loaded_paths) {
        if (const auto asset = _assets.find(key); asset != _assets.end() && asset->second->loaded()) {
            cached.insert(path);
        }
    }
    for (const std::string& path : paths) {
        if (const auto metadata = _metadata.find(path); metadata != _metadata.end()) {
            metadata->second.status = cached.contains(path) ? AssetStatus::Loaded : status_for_path(resolve(path));
        }
    }
}

void AssetManager::discover() {
    if (!content_directory_exists(_root)) {
        KIN_LOG_WARN_F("asset",
                       "asset discovery root missing",
                       (LogFields{{.name = "root", .value = _root.string()}}));
        return;
    }

    std::size_t discovered_count = 0;
    for (const std::filesystem::path& file : list_content_files(_root, true)) {
        const std::filesystem::path relative = file.lexically_relative(_root);
        const std::string path = normalized_relative_path(relative);
        AssetMetadata discovered = make_metadata(path, resolve(path));
        if (auto found = _metadata.find(discovered.path); found != _metadata.end() && found->second.status == AssetStatus::Loaded) {
            discovered.status = AssetStatus::Loaded;
            discovered.dimensions = found->second.dimensions;
        }
        _metadata[discovered.path] = discovered;
        ++discovered_count;
    }
    KIN_LOG_DEBUG_F("asset",
                    "asset discovery complete",
                    (LogFields{
                        {.name = "root", .value = _root.string()},
                        {.name = "count", .value = std::to_string(discovered_count)},
                    }));
}

std::string AssetManager::localized_path(std::string_view relative_path) const {
    // Already a localized path (as load_handle passes on): left as it is.
    if (relative_path.starts_with("l10n/")) {
        return std::string{relative_path};
    }
    if (const Localization* l10n = active_localization()) {
        return l10n->localized_path(_root, relative_path);
    }
    return std::string{relative_path};
}

std::filesystem::path AssetManager::resolve(std::string_view relative_path) const {
    return _root / std::filesystem::path{localized_path(relative_path)};
}

AssetManager::Stats AssetManager::stats() const {
    const std::size_t loaded = static_cast<std::size_t>(std::ranges::count_if(_assets, [](const auto& entry) {
        return entry.second->loaded();
    }));
    return {
        .loaded_assets = loaded,
        .registered_loaders = _loaders.size(),
    };
}

std::vector<std::string> AssetManager::loaded_asset_paths() const {
    std::vector<std::string> paths;
    paths.reserve(_loaded_paths.size());
    for (const auto& [key, path] : _loaded_paths) {
        paths.push_back(path);
    }
    std::ranges::sort(paths);
    return paths;
}

std::vector<AssetMetadata> AssetManager::assets_metadata() const {
    std::vector<AssetMetadata> result;
    result.reserve(_metadata.size());
    for (const auto& [path, metadata] : _metadata) {
        result.push_back(metadata);
    }
    std::ranges::sort(result, {}, &AssetMetadata::path);
    return result;
}

const AssetMetadata* AssetManager::metadata(std::string_view relative_path) const {
    const auto found = _metadata.find(std::string(relative_path));
    return found == _metadata.end() ? nullptr : &found->second;
}

AssetMetadata AssetManager::make_metadata(std::string relative_path, const std::filesystem::path& resolved) const {
    AssetMetadata metadata{
        .name = std::filesystem::path{relative_path}.filename().string(),
        .path = normalized_relative_path(relative_path),
        .type = infer_asset_type(relative_path),
        .status = status_for_path(resolved),
    };
    if (const std::optional<u64> size = content_file_size(resolved)) {
        metadata.size_bytes = *size;
    }
    return metadata;
}

void register_default_asset_loaders(AssetManager& assets) {
    assets.register_memory_sizer<Image>(
        [](const Image& image) { return static_cast<u64>(sizeof(Image)) + image.rgba.capacity(); });
    assets.register_memory_sizer<SkeletonAsset2D>([](const SkeletonAsset2D& rig) {
        u64 bytes = sizeof(rig) + rig.texture_asset.capacity() + rig.bones.capacity() * sizeof(Bone2D) +
                    rig.vertices.capacity() * sizeof(SkinVertex2D) + rig.indices.capacity() * sizeof(u32) +
                    rig.attachments.capacity() * sizeof(BoneAttachment2D) +
                    rig.inverse_bind.capacity() * sizeof(Affine2);
        for (const auto& b : rig.bones)
            bytes += b.name.capacity();
        for (const auto& b : rig.attachments)
            bytes += b.name.capacity();
        for (const auto& [name, clip] : rig.clips) {
            bytes += name.capacity() + sizeof(clip) + clip.tracks.capacity() * sizeof(BoneTrack2D);
            for (const auto& t : clip.tracks)
                bytes += t.keys.capacity() * sizeof(BoneKey2D);
        }
        for (const auto& [name, space] : rig.blend_spaces) {
            bytes += name.capacity() + sizeof(space) + space.points.capacity() * sizeof(SkeletonBlendPoint2D) +
                     space.triangles.capacity() * sizeof(std::array<u32, 3>);
            for (const auto& p : space.points)
                bytes += p.clip.capacity();
        }
        return bytes;
    });
    assets.register_loader<SkeletonAsset2D>([](const std::filesystem::path& path) {
        const auto source = read_content_text(path);
        std::string error;
        if (!source)
            throw std::runtime_error("skeleton file could not be read");
        auto rig = parse_skeleton2d(*source, error);
        if (!rig)
            throw std::runtime_error(error);
        return std::move(*rig);
    });
    assets.register_loader<Image>([](const std::filesystem::path& path) {
        return load_image(path);
    });
    register_animation_asset_loaders(assets);
    assets.register_loader<GameInfo>([](const std::filesystem::path& path) {
        return load_game_info(path);
    });
    assets.register_loader<InputMap>([](const std::filesystem::path& path) {
        return load_input_map(path);
    });
    register_particle_catalog_loader(assets);
#if KIN_ENABLE_AUDIO
    register_audio_catalog_loader(assets);
#endif
    register_tilemap_loader(assets);
    assets.register_loader<DialogueDocument>([](const std::filesystem::path& path) {
        DialogueLoadResult result = load_dialogue(path);
        if (!result.ok()) {
            throw std::runtime_error(result.error.empty() ? "failed to load dialogue" : result.error);
        }
        return std::move(*result.document);
    });
    assets.register_loader<PrefabAsset>([root=assets.root()](const std::filesystem::path& path) {
        EcsWorld validation_world;
        register_builtin_editor_components(validation_world);
        PrefabLoadResult result = load_prefab_asset(path, validation_world.components(),{.content_root=root});
        if (!result.ok()) {
            std::ostringstream message;
            message << "failed to load prefab";
            for (const std::string& diagnostic : result.diagnostics) {
                message << ": " << diagnostic;
            }
            throw std::runtime_error(message.str());
        }
        return std::move(*result.prefab);
    });
}

} // namespace kin
