#include <kin/renderer/backend.hpp>
#include <kin/platform/app.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/renderer/sprite_catalog.hpp>
#include <kin/renderer/static_texture_layer.hpp>
#include <iostream>

int main() {
    try {
        kin::App app{{.mode = kin::AppMode::Headless}};
        auto& window = app.create_window({.title = "renderer policy", .width = 32, .height = 32, .hidden = true});
        kin::Renderer2D renderer{kin::make_render_backend(window, false, false)};
#if !KIN_HAS_WEBGL2_RENDERER
        if (renderer.capabilities().rendering_3d)
            return 2;
        // A standalone client can supply a texture and draw a catalogue sprite
        // without pulling in the asset manager and its default scene loaders.
        kin::RgbaCanvas pixel{{1, 1}, kin::colors::white};
        kin::SpriteCatalog sprites;
        sprites.set_texture("atlas", pixel.upload(renderer));
        sprites.add({.id = "dot", .texture_id = "atlas", .source = {0, 0, 1, 1}});
        kin::ResolvedSprite dot;
        if (!sprites.resolve("dot", dot))
            return 3;
        renderer.clear();
        renderer.draw_sprite(dot.sprite, kin::Vec2f{0, 0});
        renderer.present();
#endif
        std::cout << "backend=" << renderer.backend_name() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
