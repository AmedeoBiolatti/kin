#include "material_asset3d_impl.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <kin/assets/content.hpp>
#include <kin/core/json.hpp>
#include <kin/core/json_value.hpp>
#include <kin/ecs/component.hpp>
#include <kin/render3d/assets3d.hpp>
#include <kin/render3d/material_asset3d.hpp>
#include <kin/render3d/material_graph3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace kin {
namespace {
void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}
void fields(const JsonValue& value, std::initializer_list<std::string_view> allowed) {
    require(value.is_object(), "expected object");
    for (const auto& [key, ignored] : value.members()) {
        (void)ignored;
        require(std::find(allowed.begin(), allowed.end(), key) != allowed.end(), "unknown field '" + key + "'");
    }
}
std::string text(const JsonValue& value) {
    require(value.is_string() && !value.as_string().empty() && value.as_string().size() <= 4096,
            "expected nonempty string (at most 4096 bytes)");
    return value.as_string();
}
f32 number(const JsonValue& value, f64 low, f64 high, std::string_view field) {
    require(value.is_number() && std::isfinite(value.as_number()) && value.as_number() >= low &&
                value.as_number() <= high,
            "invalid number '" + std::string(field) + "'");
    return f32(value.as_number());
}
template <class T> T enumeration(const JsonValue& value, std::initializer_list<std::pair<std::string_view, T>> values) {
    const auto name = text(value);
    for (const auto& [key, result] : values)
        if (key == name)
            return result;
    throw std::runtime_error("unknown enum value '" + name + "'");
}
MaterialTexture3D texture(const JsonValue& value) {
    if (value.is_null())
        return {};
    if (value.is_string())
        return {text(value)};
    fields(value, {"asset", "filter", "sampler"});
    require(value.find("asset") != nullptr, "texture requires 'asset'");
    MaterialTexture3D result{.asset = text(*value.find("asset"))};
    if (const auto* filter = value.find("filter"))
        result.nearest = enumeration<bool>(*filter, {{"nearest", true}, {"mipmapped", false}});
    if (const auto* v = value.find("sampler")) {
        require(!value.find("filter"), "use either filter or sampler, not both");
        if (v->is_string()) {
            require(v->as_string() == "inherit", "sampler string must be 'inherit'");
            result.reset_sampler = false;
        } else if (!v->is_null()) {
            fields(*v, {"wrap_u", "wrap_v", "min", "mag", "mip"});
            TextureSampler3D s;
            const auto wrap = [](const JsonValue& v) {
                return enumeration<Wrap3D>(
                    v, {{"clamp", Wrap3D::Clamp}, {"repeat", Wrap3D::Repeat}, {"mirror", Wrap3D::Mirror}});
            };
            const auto filter = [](const JsonValue& v) {
                return enumeration<TextureFilter3D>(
                    v, {{"nearest", TextureFilter3D::Nearest}, {"linear", TextureFilter3D::Linear}});
            };
            if (const auto* x = v->find("wrap_u"))
                s.wrap_u = wrap(*x);
            if (const auto* x = v->find("wrap_v"))
                s.wrap_v = wrap(*x);
            if (const auto* x = v->find("min"))
                s.min = filter(*x);
            if (const auto* x = v->find("mag"))
                s.mag = filter(*x);
            if (const auto* x = v->find("mip"))
                s.mip = enumeration<MipFilter3D>(
                    *x,
                    {{"none", MipFilter3D::None}, {"nearest", MipFilter3D::Nearest}, {"linear", MipFilter3D::Linear}});
            result.sampler = s;
        }
    }
    return result;
}
MaterialPatch3D patch(const JsonValue& value) {
    fields(value, {"color",
                   "base_color_linear",
                   "metallic",
                   "roughness",
                   "emissive",
                   "normal_scale",
                   "occlusion_strength",
                   "alpha_cutoff",
                   "unlit",
                   "double_sided",
                   "casts_shadow",
                   "receives_shadow",
                   "receives_decals",
                   "wireframe",
                   "blend",
                   "wrap_u",
                   "wrap_v",
                   "texture",
                   "normal",
                   "metallic_roughness",
                   "occlusion",
                   "emissive_texture",
                   "shader",
                   "shader_params",
                   "emission_color",
                   "emission_mode",
                   "subsurface",
                   "subsurface_radius",
                   "subsurface_transmission",
                   "subsurface_thickness",
                   "uv_scale",
                   "uv_offset",
                   "graph",
                   "params"});
    MaterialPatch3D result;
    if (const auto* v = value.find("emission_mode"))
        result.emission_mode = enumeration<EmissionMode3D>(
            *v, {{"base_relative", EmissionMode3D::BaseRelative}, {"independent", EmissionMode3D::Independent}});
    if (const auto* v = value.find("emission_color")) {
        require(v->is_array() && v->items().size() == 3, "emission_color requires three linear RGB numbers");
        result.emission_color = {number(v->items()[0], 0, 1e6, "emission_color"),
                                 number(v->items()[1], 0, 1e6, "emission_color"),
                                 number(v->items()[2], 0, 1e6, "emission_color")};
        require(!result.emission_mode || *result.emission_mode == EmissionMode3D::Independent,
                "emission_color requires independent emission");
        result.emission_mode = EmissionMode3D::Independent;
    } else if (value.find("emissive") && !result.emission_mode) {
        result.emission_mode = EmissionMode3D::BaseRelative; // conversion of existing base-relative material files
    }
    const auto pair = [](const JsonValue& v, const char* name) {
        require(v.is_array() && v.items().size() == 2, std::string(name) + " requires two numbers");
        return Vec2f{number(v.items()[0], -1e4, 1e4, name), number(v.items()[1], -1e4, 1e4, name)};
    };
    if (const auto* v = value.find("uv_scale"))
        result.uv_scale = pair(*v, "uv_scale");
    if (const auto* v = value.find("uv_offset"))
        result.uv_offset = pair(*v, "uv_offset");
    if (const auto* v = value.find("graph"))
        result.graph = v->is_null() ? std::filesystem::path{} : std::filesystem::path{text(*v)};
    if (const auto* v = value.find("params")) {
        require(v->is_object() && v->members().size() <= 64, "params must be an object of at most 64 values");
        for (const auto& [name, item] : v->members()) {
            MaterialGraphValue3D g;
            if (item.is_number()) {
                g.value[0] = number(item, -1e9, 1e9, "params");
                g.count = 1;
            } else if (item.is_array()) {
                require(item.items().size() >= 2 && item.items().size() <= 4, "a param's numbers are 1 to 4");
                for (size_t i = 0; i < item.items().size(); ++i)
                    g.value[i] = number(item.items()[i], -1e9, 1e9, "params");
                g.count = u32(item.items().size());
            } else if (!item.is_null()) {
                g.texture = texture(item); // a texture parameter's map
                require(!g.texture->asset.empty(), "a texture param needs a texture");
            }
            // Keep a null reset until binding so a misspelled parameter still produces a diagnostic.
            result.params[name] = g;
        }
    }
    if (const auto* v = value.find("shader"))
        result.shader = v->is_null() ? std::filesystem::path{} : std::filesystem::path{text(*v)};
    if (const auto* v = value.find("shader_params")) {
        require(v->is_array() && v->items().size() == 16, "shader_params requires 16 finite numbers");
        std::array<f32, 16> params;
        for (size_t i = 0; i < 16; ++i)
            params[i] = number(v->items()[i], -std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max(),
                               "shader_params");
        result.shader_params = params;
    }
    if (const auto* color = value.find("color")) {
        const auto channel = [](const JsonValue& value) {
            number(value, 0, 255, "color channel");
            require(std::floor(value.as_number()) == value.as_number(), "color channels must be sRGB bytes");
        };
        if (color->is_array()) {
            require(color->items().size() == 3 || color->items().size() == 4, "color requires three or four channels");
            for (const auto& value : color->items())
                channel(value);
        } else {
            fields(*color, {"r", "g", "b", "a"});
            for (const auto& [key, value] : color->members()) {
                (void)key;
                channel(value);
            }
        }
        std::string error;
        auto parsed = component_field_value_from_json(ComponentFieldKind::Color, *color, error);
        require(parsed.has_value(), "invalid color: " + error);
        result.color = std::get<Color>(*parsed);
    }
    if (const auto* v = value.find("base_color_linear")) {
        require(!result.color, "choose color or base_color_linear");
        require(v->is_array() && (v->items().size() == 3 || v->items().size() == 4),
                "base_color_linear requires RGB or RGBA");
        const auto channel = [&](size_t i) { return number(v->items()[i], 0, 1, "base_color_linear"); };
        result.base_color_linear = {channel(0), channel(1), channel(2), v->items().size() == 4 ? channel(3) : 1.f};
    }
#define NUMBER(name, low, high)                                                                                        \
    if (const auto* v = value.find(#name))                                                                             \
    result.name = number(*v, low, high, #name)
    NUMBER(metallic, 0, 1);
    NUMBER(roughness, 0, 1);
    NUMBER(emissive, 0, 1e6);
    NUMBER(normal_scale, 0, 100);
    NUMBER(occlusion_strength, 0, 1);
    NUMBER(alpha_cutoff, 0, 1);
    NUMBER(subsurface, 0, 1);
    NUMBER(subsurface_thickness, 0, 1e3);
#undef NUMBER
    if (const auto* v = value.find("subsurface_radius")) {
        if (v->is_string()) {
            static constexpr std::pair<std::string_view, SubsurfacePreset3D> presets[] = {
                {"skin", SubsurfacePreset3D::Skin}, {"marble", SubsurfacePreset3D::Marble},
                {"wax", SubsurfacePreset3D::Wax},   {"jade", SubsurfacePreset3D::Jade},
                {"milk", SubsurfacePreset3D::Milk}, {"leaf", SubsurfacePreset3D::Leaf}};
            const auto found = std::find_if(std::begin(presets), std::end(presets),
                                            [&](const auto& p) { return p.first == v->as_string(); });
            require(found != std::end(presets),
                    "subsurface_radius: a preset (skin, marble, wax, jade, milk, leaf) or three numbers");
            result.subsurface_radius = subsurface_radius3d(found->second);
        } else {
            require(v->is_array() && v->items().size() == 3, "subsurface_radius requires three numbers (world units)");
            result.subsurface_radius = {number(v->items()[0], 0, 1e3, "subsurface_radius"),
                                        number(v->items()[1], 0, 1e3, "subsurface_radius"),
                                        number(v->items()[2], 0, 1e3, "subsurface_radius")};
        }
    }
#define BOOLEAN(name)                                                                                                  \
    if (const auto* v = value.find(#name)) {                                                                           \
        require(v->is_bool(), "expected bool '" #name "'");                                                            \
        result.name = v->as_bool();                                                                                    \
    }
    BOOLEAN(subsurface_transmission);
    BOOLEAN(unlit);
    BOOLEAN(double_sided);
    BOOLEAN(casts_shadow);
    BOOLEAN(receives_shadow);
    BOOLEAN(receives_decals);
    BOOLEAN(wireframe);
#undef BOOLEAN
    if (const auto* v = value.find("blend"))
        result.blend = enumeration<Blend3D>(*v, {{"opaque", Blend3D::Opaque},
                                                 {"alpha", Blend3D::Alpha},
                                                 {"additive", Blend3D::Additive},
                                                 {"mask", Blend3D::Mask}});
    const auto wrap = [](const JsonValue& v) {
        return enumeration<Wrap3D>(v,
                                   {{"clamp", Wrap3D::Clamp}, {"repeat", Wrap3D::Repeat}, {"mirror", Wrap3D::Mirror}});
    };
    if (const auto* v = value.find("wrap_u"))
        result.wrap_u = wrap(*v);
    if (const auto* v = value.find("wrap_v"))
        result.wrap_v = wrap(*v);
#define TEXTURE(name)                                                                                                  \
    if (const auto* v = value.find(#name))                                                                             \
    result.name = texture(*v)
    TEXTURE(texture);
    TEXTURE(normal);
    TEXTURE(metallic_roughness);
    TEXTURE(occlusion);
    TEXTURE(emissive_texture);
#undef TEXTURE
    return result;
}
MaterialVariant3D layer(const JsonValue& value, bool root) {
    if (!root)
        fields(value, {"material", "parts"});
    MaterialVariant3D result;
    if (const auto* material = value.find("material"))
        result.material = patch(*material);
    if (const auto* parts = value.find("parts")) {
        require(parts->is_array() && parts->items().size() <= 256, "parts must be an array of at most 256 rules");
        std::set<std::string> selectors;
        for (const auto& item : parts->items()) {
            fields(item, {"part", "material"});
            const auto* selector = item.find("part");
            const auto* material = item.find("material");
            require(selector && material, "part rule requires 'part' and 'material'");
            MaterialPartPatch3D part;
            if (selector->is_number()) {
                const auto n = selector->as_number();
                require(std::isfinite(n) && n >= 0 && n <= std::numeric_limits<u32>::max() && std::floor(n) == n,
                        "invalid part index");
                part.index = u32(n);
            } else
                part.name = text(*selector);
            const auto key = part.index ? "index:" + std::to_string(*part.index) : "name:" + part.name;
            require(selectors.insert(key).second, "duplicate part selector '" + key + "'");
            part.material = patch(*material);
            result.parts.push_back(std::move(part));
        }
    }
    return result;
}
void merge_texture(std::optional<MaterialTexture3D>& to, const std::optional<MaterialTexture3D>& from) {
    if (!from)
        return;
    if (!from->reset_sampler && to && !to->asset.empty())
        to->asset = from->asset; // inherit the nearest earlier layer's sampler, including a legacy filter
    else
        to = from;
}
void merge(MaterialPatch3D& to, const MaterialPatch3D& from) {
#define FIELD(name)                                                                                                    \
    if (from.name)                                                                                                     \
    to.name = from.name
    FIELD(shader);
    FIELD(shader_params);
    if (from.color || from.base_color_linear) {
        to.color = from.color;
        to.base_color_linear = from.base_color_linear;
    }
    FIELD(metallic);
    FIELD(roughness);
    FIELD(emissive);
    FIELD(emission_color);
    FIELD(emission_mode);
    FIELD(subsurface);
    FIELD(subsurface_radius);
    FIELD(subsurface_transmission);
    FIELD(subsurface_thickness);
    FIELD(normal_scale);
    FIELD(occlusion_strength);
    FIELD(alpha_cutoff);
    FIELD(unlit);
    FIELD(double_sided);
    FIELD(casts_shadow);
    FIELD(receives_shadow);
    FIELD(receives_decals);
    FIELD(wireframe);
    FIELD(blend);
    FIELD(wrap_u);
    FIELD(wrap_v);
    FIELD(uv_scale);
    FIELD(uv_offset);
    if (from.graph && to.graph && from.graph != to.graph)
        to.params.clear(); // a different graph has a different parameter layout
    FIELD(graph);
#undef FIELD
    merge_texture(to.texture, from.texture);
    merge_texture(to.normal, from.normal);
    merge_texture(to.metallic_roughness, from.metallic_roughness);
    merge_texture(to.occlusion, from.occlusion);
    merge_texture(to.emissive_texture, from.emissive_texture);
    for (const auto& [name, value] : from.params) {
        auto& current = to.params[name];
        if (value.texture && current.texture)
            merge_texture(current.texture, value.texture);
        else
            current = value;
    }
}
void apply_layer(std::vector<MaterialPatch3D>& patches, const MaterialVariant3D& layer, const Model3D& model) {
    for (auto& target : patches)
        merge(target, layer.material);
    std::set<size_t> selected;
    for (const auto& rule : layer.parts) {
        size_t index = model.parts.size();
        if (rule.index)
            index = *rule.index;
        else {
            for (size_t i = 0; i < model.parts.size(); ++i)
                if (model.parts[i].name == rule.name) {
                    require(index == model.parts.size(), "ambiguous part name '" + rule.name + "'; use a part index");
                    index = i;
                }
        }
        require(index < model.parts.size(),
                "part selector not found: " + (rule.index ? std::to_string(*rule.index) : rule.name));
        require(selected.insert(index).second, "multiple rules select the same part");
        merge(patches[index], rule.material);
    }
}

// Resolve layers before loading textures or shaders. Overridden references need no resources or watches.
void apply_asset(std::vector<MaterialPatch3D>& patches, const MaterialsAsset3D& asset, std::string_view variant,
                 const Model3D& model, const std::filesystem::path& root, std::vector<std::filesystem::path>& files) {
    const auto source = (root / asset.source).lexically_normal();
    require(std::ranges::find(files, source) == files.end(), "material parent cycle at " + source.string());
    require(files.size() < 16, "material parent chain exceeds 16 files at " + source.string());
    files.push_back(source);
    if (!asset.parent.empty()) {
        auto parent = load_materials3d_asset((root / asset.parent).lexically_normal());
        if (!parent)
            throw std::runtime_error(parent.diagnostics.front());
        apply_asset(patches, *parent, asset.parent_variant, model, root, files);
    }
    apply_layer(patches, asset.base, model);
    if (!variant.empty()) {
        const auto selected = asset.variants.find(std::string(variant));
        require(selected != asset.variants.end(),
                "unknown material variant '" + std::string(variant) + "' in " + source.string());
        apply_layer(patches, selected->second, model);
    }
}
} // namespace

namespace {

// A float as the shortest decimal that reads back as it (0.73, not 0.7300000190734863).
f64 tidy(f32 v) {
    char text[32];
    for (int digits = 6; digits <= 9; ++digits) {
        std::snprintf(text, sizeof text, "%.*g", digits, double(v));
        if (std::strtof(text, nullptr) == v)
            break;
    }
    return std::strtod(text, nullptr);
}

const char* wrap_name(Wrap3D wrap) {
    return wrap == Wrap3D::Repeat ? "repeat" : wrap == Wrap3D::Mirror ? "mirror" : "clamp";
}

void write_texture(JsonWriter& json, const MaterialTexture3D& texture) {
    if (texture.asset.empty()) {
        json.value_null(); // clears the imported map
        return;
    }
    if (!texture.sampler && !texture.nearest && texture.reset_sampler) {
        json.value(texture.asset.generic_string());
        return;
    }
    json.begin_object().field("asset", texture.asset.generic_string());
    if (texture.sampler) {
        const auto& s = *texture.sampler;
        const auto filter = [](TextureFilter3D f) { return f == TextureFilter3D::Nearest ? "nearest" : "linear"; };
        json.key("sampler")
            .begin_object()
            .field("wrap_u", wrap_name(s.wrap_u))
            .field("wrap_v", wrap_name(s.wrap_v))
            .field("min", filter(s.min))
            .field("mag", filter(s.mag))
            .field("mip", s.mip == MipFilter3D::None      ? "none"
                          : s.mip == MipFilter3D::Nearest ? "nearest"
                                                          : "linear")
            .end_object();
    } else if (!texture.reset_sampler) {
        json.field("sampler", "inherit");
    } else {
        json.field("filter", "nearest");
    }
    json.end_object();
}

void write_patch(JsonWriter& json, const MaterialPatch3D& p) {
    json.begin_object();
    if (p.color)
        json.key("color")
            .begin_array()
            .value(u32(p.color->r))
            .value(u32(p.color->g))
            .value(u32(p.color->b))
            .value(u32(p.color->a))
            .end_array();
    if (const auto& c = p.base_color_linear)
        json.key("base_color_linear")
            .begin_array()
            .value(tidy(c->r))
            .value(tidy(c->g))
            .value(tidy(c->b))
            .value(tidy(c->a))
            .end_array();
    if (p.shader)
        p.shader->empty() ? json.key("shader").value_null() : json.field("shader", p.shader->generic_string());
    if (p.shader_params) {
        json.key("shader_params").begin_array();
        for (const f32 v : *p.shader_params)
            json.value(tidy(v));
        json.end_array();
    }
#define NUMBER(name)                                                                                                   \
    if (p.name)                                                                                                        \
    json.field(#name, tidy(*p.name))
    NUMBER(metallic);
    NUMBER(roughness);
    NUMBER(emissive);
    NUMBER(normal_scale);
    NUMBER(occlusion_strength);
    NUMBER(alpha_cutoff);
#undef NUMBER
#define BOOLEAN(name)                                                                                                  \
    if (p.name)                                                                                                        \
    json.field(#name, *p.name)
    BOOLEAN(unlit);
    BOOLEAN(double_sided);
    BOOLEAN(casts_shadow);
    BOOLEAN(receives_shadow);
    BOOLEAN(receives_decals);
    BOOLEAN(wireframe);
#undef BOOLEAN
    if (p.blend)
        json.field("blend", *p.blend == Blend3D::Alpha      ? "alpha"
                            : *p.blend == Blend3D::Additive ? "additive"
                            : *p.blend == Blend3D::Mask     ? "mask"
                                                            : "opaque");
    if (p.wrap_u)
        json.field("wrap_u", wrap_name(*p.wrap_u));
    if (p.wrap_v)
        json.field("wrap_v", wrap_name(*p.wrap_v));
    if (p.emission_mode)
        json.field("emission_mode", *p.emission_mode == EmissionMode3D::Independent ? "independent" : "base_relative");
    if (p.emission_color)
        json.key("emission_color")
            .begin_array()
            .value(tidy(p.emission_color->r))
            .value(tidy(p.emission_color->g))
            .value(tidy(p.emission_color->b))
            .end_array();
    if (p.subsurface)
        json.field("subsurface", tidy(*p.subsurface));
    if (p.subsurface_radius)
        json.key("subsurface_radius")
            .begin_array()
            .value(tidy(p.subsurface_radius->r))
            .value(tidy(p.subsurface_radius->g))
            .value(tidy(p.subsurface_radius->b))
            .end_array();
    if (p.subsurface_transmission)
        json.field("subsurface_transmission", *p.subsurface_transmission);
    if (p.subsurface_thickness)
        json.field("subsurface_thickness", tidy(*p.subsurface_thickness));
    if (p.graph)
        p.graph->empty() ? json.key("graph").value_null() : json.field("graph", p.graph->generic_string());
    if (!p.params.empty()) {
        json.key("params").begin_object();
        for (const auto& [name, v] : p.params) {
            json.key(name);
            if (v.texture) {
                write_texture(json, *v.texture);
            } else if (!v.count) {
                json.value_null();
            } else if (v.count == 1) {
                json.value(tidy(v.value[0]));
            } else {
                json.begin_array();
                for (u32 i = 0; i < v.count; ++i)
                    json.value(tidy(v.value[i]));
                json.end_array();
            }
        }
        json.end_object();
    }
    if (p.uv_scale)
        json.key("uv_scale").begin_array().value(tidy(p.uv_scale->x)).value(tidy(p.uv_scale->y)).end_array();
    if (p.uv_offset)
        json.key("uv_offset").begin_array().value(tidy(p.uv_offset->x)).value(tidy(p.uv_offset->y)).end_array();
#define TEXTURE(name)                                                                                                  \
    if (p.name) {                                                                                                      \
        json.key(#name);                                                                                               \
        write_texture(json, *p.name);                                                                                  \
    }
    TEXTURE(texture);
    TEXTURE(normal);
    TEXTURE(metallic_roughness);
    TEXTURE(occlusion);
    TEXTURE(emissive_texture);
#undef TEXTURE
    json.end_object();
}

void write_layer(JsonWriter& json, const MaterialVariant3D& layer) {
    json.key("material");
    write_patch(json, layer.material);
    if (layer.parts.empty())
        return;
    json.key("parts").begin_array();
    for (const auto& part : layer.parts) {
        json.begin_object();
        if (part.index)
            json.field("part", *part.index);
        else
            json.field("part", part.name);
        json.key("material");
        write_patch(json, part.material);
        json.end_object();
    }
    json.end_array();
}

} // namespace

std::string write_materials3d_asset(const MaterialsAsset3D& asset) {
    std::ostringstream out;
    JsonWriter json(out);
    json.begin_object().field("schema", "kin.materials3d/1");
    if (!asset.parent.empty()) {
        if (asset.parent_variant.empty())
            json.field("parent", asset.parent.generic_string());
        else
            json.key("parent")
                .begin_object()
                .field("asset", asset.parent.generic_string())
                .field("variant", asset.parent_variant)
                .end_object();
    }
    write_layer(json, asset.base);
    if (!asset.variants.empty()) {
        json.key("variants").begin_object();
        for (const auto& [name, variant] : asset.variants) {
            json.key(name).begin_object();
            write_layer(json, variant);
            json.end_object();
        }
        json.end_object();
    }
    json.end_object();
    out << '\n';
    return out.str();
}

Result3D<MaterialsAsset3D> parse_materials3d_asset(std::string_view input, const std::filesystem::path& source) {
    Result3D<MaterialsAsset3D> result;
    try {
        require(input.size() <= 1024 * 1024, "material source exceeds 1 MiB");
        const auto parsed = parse_json(input);
        require(parsed.ok(), "invalid JSON: " + parsed.error);
        const auto& json = *parsed.value;
        fields(json, {"schema", "parent", "material", "parts", "variants"});
        const auto* schema = json.find("schema");
        require(schema && schema->is_string() && schema->as_string() == "kin.materials3d/1",
                "unsupported material schema");
        MaterialsAsset3D asset{.source = source.lexically_normal(), .base = layer(json, true)};
        if (const auto* parent = json.find("parent")) {
            if (parent->is_object()) {
                fields(*parent, {"asset", "variant"});
                require(parent->find("asset"), "a parent requires an asset");
                asset.parent = text(*parent->find("asset"));
                if (const auto* v = parent->find("variant"))
                    asset.parent_variant = text(*v);
            } else {
                asset.parent = text(*parent);
            }
            asset.parent = asset.parent.lexically_normal();
            require(!asset.parent.has_root_path() && *asset.parent.begin() != ".." && asset.parent != ".",
                    "parent must be a path under the content root");
        }
        if (const auto* variants = json.find("variants")) {
            require(variants->is_object() && variants->members().size() <= 128,
                    "variants must be an object of at most 128 variants");
            for (const auto& [name, value] : variants->members()) {
                require(!name.empty() && name.size() <= 4096, "invalid variant name");
                asset.variants.emplace(name, layer(value, false));
            }
        }
        result.value = std::move(asset);
    } catch (const std::exception& error) {
        result.diagnostics.push_back(source.string() + ": " + error.what());
    }
    return result;
}
Result3D<MaterialsAsset3D> load_materials3d_asset(const std::filesystem::path& source) {
    const auto bytes = content_file_size(source);
    if (!bytes || *bytes > 1024 * 1024)
        return {{}, {source.string() + ": source missing or exceeds 1 MiB"}};
    const auto text = read_content_text(source);
    if (!text)
        return {{}, {source.string() + ": cannot read material source"}};
    return parse_materials3d_asset(*text, source);
}

MaterialBinding3D build_materials3d_binding(const MaterialsAsset3D& asset, const std::shared_ptr<const Model3D>& model,
                                            std::string_view variant, Assets3D& assets) {
    require(model && model->valid() && model->parts.size() <= 4096,
            "materials require a valid model with at most 4096 parts");
    std::vector<MaterialPatch3D> patches(model->parts.size());
    MaterialBinding3D result{.model = model};
    apply_asset(patches, asset, variant, *model, assets.root(), result.source_files);
    // A per-build lookup also shares maps when the bounded library cache is off.
    std::map<std::tuple<std::filesystem::path, bool, bool>, Texture> textures;
    const auto resolve = [&](const MaterialTexture3D& reference, bool srgb) -> Texture {
        if (reference.asset.empty())
            return {};
        const auto path = (assets.root() / reference.asset).lexically_normal();
        auto [entry, added] = textures.try_emplace(std::tuple{path, false, srgb});
        if (added) {
            std::string error;
            entry->second = assets.load_texture(path, false, srgb).value_or({});
            error = kin::diagnostics3d_text(assets.diagnostics());
            require(bool(entry->second), "texture '" + path.string() + "': " + error);
            result.source_files.push_back(path);
        }
        return entry->second;
    };
    std::map<std::filesystem::path, MaterialShader3D> shaders;
    const auto resolve_shader = [&](const std::filesystem::path& source) {
        const auto path = (assets.root() / source).lexically_normal();
        auto [entry, added] = shaders.try_emplace(path);
        if (added) {
            std::string error;
            entry->second = assets.load_material_shader(path).value_or({});
            error = kin::diagnostics3d_text(assets.diagnostics());
            require(bool(entry->second), error);
            result.source_files.push_back(path);
        }
        return entry->second;
    };
    std::map<std::filesystem::path, MaterialGraphShader3D> graphs;
    const auto resolve_graph = [&](const std::filesystem::path& source) -> const MaterialGraphShader3D& {
        const auto path = (assets.root() / source).lexically_normal();
        auto [entry, added] = graphs.try_emplace(path);
        if (added) {
            auto loaded = assets.load_material_graph(path);
            require(bool(loaded), kin::diagnostics3d_text(assets.diagnostics()));
            entry->second = std::move(*loaded);
            result.source_files.push_back(path);
            result.source_files.push_back(path.string() + ".spv"); // its cooked form, when edited, too
        }
        return entry->second;
    };
    result.materials.reserve(model->parts.size());
    for (size_t i = 0; i < patches.size(); ++i) {
        const auto& p = patches[i];
        auto material = model->parts[i].material;
#define FIELD(name)                                                                                                    \
    if (p.name)                                                                                                        \
    material.name = *p.name
        if (p.shader_params) // a custom shader's 16 floats (a graph's "params" fill the rest of them below)
            std::copy(p.shader_params->begin(), p.shader_params->end(), material.shader_params.begin());
        if (p.color) {
            material.color = *p.color;
            material.base_color_source = {};
        }
        if (p.base_color_linear)
            material.set_base_color(*p.base_color_linear);
        FIELD(metallic);
        FIELD(roughness);
        FIELD(emissive);
        FIELD(emission_color);
        FIELD(emission_mode);
        FIELD(subsurface);
        FIELD(subsurface_radius);
        FIELD(subsurface_transmission);
        FIELD(subsurface_thickness);
        FIELD(normal_scale);
        FIELD(occlusion_strength);
        FIELD(alpha_cutoff);
        FIELD(unlit);
        FIELD(double_sided);
        FIELD(casts_shadow);
        FIELD(receives_shadow);
        FIELD(receives_decals);
        FIELD(wireframe);
        FIELD(blend);
        FIELD(wrap_u);
        FIELD(wrap_v);
        FIELD(uv_scale);
        FIELD(uv_offset);
#undef FIELD
#define TEXTURE(name, srgb, slot)                                                                                      \
    if (p.name) {                                                                                                      \
        material.name = resolve(*p.name, srgb);                                                                        \
        if (p.name->reset_sampler) {                                                                                   \
            material.texture_samplers[slot] = p.name->sampler;                                                         \
            if (!p.name->sampler && material.name)                                                                     \
                material.texture_samplers[slot] = legacy_sampler3d(                                                    \
                    p.name->nearest ? ScaleMode::Nearest : ScaleMode::Mipmapped, material.wrap_u, material.wrap_v);    \
        }                                                                                                              \
    }
        TEXTURE(texture, true, 0);
        TEXTURE(emissive_texture, true, 4);
        TEXTURE(metallic_roughness, false, 1);
        TEXTURE(normal, false, 2);
        TEXTURE(occlusion, false, 3);
#undef TEXTURE
        if (p.shader) {
            material.shader = {};
            if (!p.shader->empty()) {
                material.shader = resolve_shader(*p.shader);
            }
        }
        // The graph, then its parameters: their values in shader_params, their textures in their slots.
        const CompiledMaterialGraph3D* layout = nullptr;
        if (p.graph) {
            material.surface = {};
            if (!p.graph->empty()) {
                const auto& g = resolve_graph(*p.graph);
                material.surface = g.surface;
                layout = &g.graph;
            }
        }
        // (A layer clearing the graph clears what its parameters did, the earlier layers' values with it.)
        require(p.params.empty() || layout || (p.graph && p.graph->empty()), "params without a graph");
        if (layout) {
            std::map<std::string, std::array<f32, 4>> values;
            std::vector<std::filesystem::path> layers; // the graph maps', by layer (an empty path: white)
            for (const auto& [name, v] : p.params) {
                const auto param = std::ranges::find(layout->parameters, name, &MaterialGraphParameter3D::name);
                require(param != layout->parameters.end(), "the graph has no parameter '" + name + "'");
                if (!v.count && !v.texture)
                    continue;
                if (param->type == GraphType3D::Texture && param->layered()) {
                    require(v.texture.has_value(), "parameter '" + name + "' is a texture");
                    if (layers.size() <= param->layer)
                        layers.resize(param->layer + 1);
                    layers[param->layer] = v.texture->asset;
                    continue;
                }
                if (param->type == GraphType3D::Texture) {
                    require(v.texture.has_value(), "parameter '" + name + "' is a texture");
                    const u32 slot = u32(param->slot);
                    Texture bound = resolve(*v.texture, param->srgb);
                    switch (param->slot) {
                    case MaterialMap3D::BaseColor:
                        material.texture = bound;
                        break;
                    case MaterialMap3D::MetallicRoughness:
                        material.metallic_roughness = bound;
                        break;
                    case MaterialMap3D::Normal:
                        material.normal = bound;
                        break;
                    case MaterialMap3D::Occlusion:
                        material.occlusion = bound;
                        break;
                    case MaterialMap3D::Emissive:
                        material.emissive_texture = bound;
                        break;
                    default:
                        break;
                    }
                    if (v.texture->reset_sampler) {
                        material.texture_samplers[slot] = v.texture->sampler;
                        if (!v.texture->sampler)
                            material.texture_samplers[slot] =
                                legacy_sampler3d(v.texture->nearest ? ScaleMode::Nearest : ScaleMode::Mipmapped,
                                                 material.wrap_u, material.wrap_v);
                    }
                } else {
                    require(v.count >= 1 && v.count <= param->size,
                            "parameter '" + name + "' takes " + std::to_string(param->size) + " number(s)");
                    require((!param->min || v.value[0] >= *param->min) && (!param->max || v.value[0] <= *param->max),
                            "parameter '" + name + "' is outside its declared range");
                    std::array<f32, 4> value = param->value;
                    for (u32 k = 0; k < v.count; ++k)
                        value[k] = v.value[k];
                    values[name] = value;
                }
            }
            material.shader_params = material_graph_params3d(*layout, values);
            // Its maps past the five slots, as one array (none without 3D: the graph's stand-in draws nothing).
            material.graph_maps = {};
            if (!layers.empty() && assets.renderer().available()) {
                auto maps = assets.load_map_array(layers).value_or({});
                require(bool(maps), "the graph maps: " + kin::diagnostics3d_text(assets.diagnostics()));
                for (const auto& layer : layers)
                    if (!layer.empty())
                        result.source_files.push_back((assets.root() / layer).lexically_normal());
                material.graph_maps = std::move(maps);
            }
        }
        result.materials.push_back(std::move(material));
    }
    std::ranges::sort(result.source_files);
    result.source_files.erase(std::unique(result.source_files.begin(), result.source_files.end()),
                              result.source_files.end());
    return result;
}
} // namespace kin
