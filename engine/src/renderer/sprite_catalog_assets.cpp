#include <kin/renderer/sprite_catalog.hpp>

#include <kin/assets/asset_server.hpp>
#include <kin/platform/log.hpp>
#include <kin/renderer/renderer2d.hpp>

namespace kin {
namespace {

void warn_direct_sprite_outside_texture(const std::filesystem::path& path,
                                        const SpriteDefinition& sprite_def,
                                        const TextureAssetRef& texture_ref) {
    if (!sprite_def.sheet_id.empty() || !texture_ref.texture.valid()) {
        return;
    }

    const Vec2i texture_size = texture_ref.texture.size();
    if (sprite_def.source.x >= 0.0f && sprite_def.source.y >= 0.0f &&
        sprite_def.source.x + sprite_def.source.w <= static_cast<f32>(texture_size.x) &&
        sprite_def.source.y + sprite_def.source.h <= static_cast<f32>(texture_size.y)) {
        return;
    }

    KIN_LOG_WARN_F("asset",
                   "sprite catalog direct sprite source is outside texture",
                   (LogFields{
                       {.name = "path", .value = path.string()},
                       {.name = "type", .value = "SpriteCatalog"},
                       {.name = "sprite", .value = sprite_def.id},
                       {.name = "texture", .value = sprite_def.texture_id},
                       {.name = "texture_w", .value = std::to_string(texture_size.x)},
                       {.name = "texture_h", .value = std::to_string(texture_size.y)},
                       {.name = "source_x", .value = std::to_string(sprite_def.source.x)},
                       {.name = "source_y", .value = std::to_string(sprite_def.source.y)},
                       {.name = "source_w", .value = std::to_string(sprite_def.source.w)},
                       {.name = "source_h", .value = std::to_string(sprite_def.source.h)},
                   }));
}

} // namespace

SpriteCatalog load_sprite_catalog(AssetManager& assets, Renderer2D& renderer, const std::filesystem::path& path) {
    SpriteCatalog catalog = load_sprite_catalog(path);
    std::vector<TextureAssetRef> textures;
    textures.reserve(catalog.textures().size());
    for (const auto& [id, texture] : catalog.textures()) {
        textures.push_back(texture);
    }
    for (const TextureAssetRef& texture : textures) {
        if (texture.path.empty()) {
            continue;
        }
        const std::shared_ptr<const Image> image = assets.load<Image>(texture.path);
        catalog.set_texture(texture.id, texture.path, renderer.create_texture_from_rgba(image->rgba.data(), image->size));
    }
    for (const auto& [id, sprite_def] : catalog.sprites()) {
        (void)id;
        if (!sprite_def.sheet_id.empty()) {
            continue;
        }
        const TextureAssetRef* texture_ref = catalog.texture(sprite_def.texture_id);
        if (texture_ref) {
            warn_direct_sprite_outside_texture(path, sprite_def, *texture_ref);
        }
    }
    return catalog;
}

void register_sprite_catalog_loader(AssetManager& assets, Renderer2D& renderer) {
    assets.register_loader<SpriteCatalog>([&assets, &renderer](const std::filesystem::path& path) {
        return load_sprite_catalog(assets, renderer, path);
    });
}

void register_sprite_catalog_async_loader(AssetServer& server) {
    server.register_async_loader<SpriteCatalog>(
        [](const std::filesystem::path& path, LoadContext& ctx) {
            SpriteCatalog catalog = load_sprite_catalog(path);
            for (const auto& [id, texture] : catalog.textures()) {
                if (!texture.path.empty()) {
                    ctx.require<Image>(texture.path);
                }
            }
            return catalog;
        });
}

} // namespace kin
