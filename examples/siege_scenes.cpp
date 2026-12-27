#include <kin/core/profile.hpp>
#include "arena_3d.hpp"
#include "arena_art.hpp"
#include "example_common.hpp"
#include "siege_audio.hpp"
#include "workloads.hpp"

#include <kin/anim/track.hpp>
#include <kin/assets/content.hpp>
#include <kin/core/json.hpp>
#include <kin/l10n/localization.hpp>
#include <kin/save/save_store.hpp>
#include <kin/scene/transitions.hpp>
#include <kin/ui2/widgets.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>

namespace examples {
namespace {

constexpr Color ink = Color::rgb(226, 236, 242);
constexpr Color muted = Color::rgb(146, 170, 186);
constexpr Color teal = Color::rgb(103, 226, 206);
constexpr Color gold = Color::rgb(236, 214, 160);

// What the scenes of one app run share: options, sound, and the best run.
struct Siege {
    Siege(Options o, bool tool_run) : options(std::move(o)), audio(options.mute || options.benchmark || tool_run) {
        if (!tool_run) {
            best.emplace();
            // The language chosen last time (--locale, when given, still wins).
            if (Localization* l10n = active_localization(); l10n && !best->locale().empty()) {
                l10n->set_locale(best->locale());
            }
        }
    }
    Options options;
    SiegeAudio audio;
    std::optional<BestRunStore> best; // none in tool runs
};

std::string clock_text(float seconds) {
    const int s = std::max(0, static_cast<int>(seconds));
    char text[16];
    std::snprintf(text, sizeof text, "%02d:%02d", s / 60, s % 60);
    return text;
}

// Native-pixel UI over the whole window, in density-independent units.
struct Screen {
    Renderer2D& renderer;
    ui2::Context& ui;
    float dpi = 1, w = 0, h = 0;

    ui2::TextStyle style(float points, Color color) const {
        const float size = std::min(32.0f, points * dpi);
        return {.font = siege_ui_font(size), .scale = points * dpi / size, .color = color};
    }
    Rectf px(Rectf r) const { return {r.x * dpi, r.y * dpi, r.w * dpi, r.h * dpi}; }
    float width(std::string_view value, float points) const {
        const ui2::TextStyle s = style(points, ink);
        return ui2::measure_text(s.font, value, s.scale).x / dpi;
    }
    void text(std::string_view value, float x, float y, float points, Color color) const {
        ui.text(value, {x * dpi, y * dpi}, style(points, color));
    }
    void centered(std::string_view value, float y, float points, Color color) const {
        text(value, (w - width(value, points)) * .5f, y, points, color);
    }
};

Color with_alpha(Color c, float alpha) {
    c.a = static_cast<u8>(std::clamp(static_cast<float>(c.a) * alpha, 0.0f, 255.0f));
    return c;
}

// An entrance for titles: rises into place while fading in (kin property tracks).
float rise(float t) {
    static const PropertyTrack track{.property = "rise", .keys = {{.time = 0, .value = 1.0f}, {.time = .7f, .value = 0.0f, .easing = Easing::EaseOut}}};
    return std::get<f32>(sample(track, t));
}

std::unique_ptr<Scene> make_title(std::shared_ptr<Siege> siege);
std::unique_ptr<Scene> make_results(std::shared_ptr<Siege> siege, RunResult result);

class ArenaScene final : public Scene {
public:
    ArenaScene(std::shared_ptr<Siege> siege, bool autoplay, bool from_title)
        : _siege(std::move(siege)), _arena(_siege->options.enemies), _autoplay(autoplay), _from_title(from_title) {}
    std::string_view name() const override { return "Signal Siege"; }
    EcsWorld* world() override { return &_arena.world; }
    void on_enter(SceneContext& ctx) override {
        _seed = rng_detail::to_u64(ctx.rng); _arena.reset(_seed);
        // Tool runs play themselves; a run chosen on the title plays as chosen.
        if (!_from_title) _autoplay = _autoplay || _siege->options.benchmark || ctx.app.headless();
        _power_grid = _siege->options.power_grid;
        if (!ctx.app.headless()) ctx.app.open_gamepads();
        _siege->audio.set_drone(true);
    }
    void update(SceneContext& ctx) override {
        _siege->audio.update(ctx.dt);
        if (ctx.input.pressed("quit")) {
            if (_power_grid) { _power_grid = false; return; }
            if (_from_title) { ctx.scenes.push(transition_to(make_title(_siege), TransitionKind::Crossfade, .6f)); return; }
            ctx.app.quit();
        }
        if (ctx.input.pressed("power_grid")) { _power_grid = !_power_grid; return; }
        if (ctx.input.pressed("pause")) _paused = !_paused;
        if (ctx.input.pressed("autoplay")) _autoplay = !_autoplay;
        if (ctx.input.pressed("reset")) {
            _arena.reset(_seed); _power_grid = false; _paused = false; _power_state = {}; _hud.reset(); _ending = -1;
        }
        if (_paused || _power_grid) return;
        const Vec2f mouse = ctx.renderer.window_to_logical(ctx.input.mouse_pos());
        Vec2f aim = _camera.screen_to_world(mouse);
#if defined(KIN_EXPERIMENTAL_3D)
        // In 3D the mouse aims where it points on the plane the ships fly in.
        if (_siege->options.view_3d && _painter3d.ready()) {
            aim = _painter3d.screen_to_world(mouse).value_or(_arena.player);
        }
#endif
        ArenaInput input{.move = {
            float(ctx.input.held("right")) - float(ctx.input.held("left")),
            float(ctx.input.held("down")) - float(ctx.input.held("up"))},
            .aim = {aim.x - _arena.player.x, aim.y - _arena.player.y},
            .fire = ctx.input.held("fire"), .dash = ctx.input.pressed("dash")};
        _arena.step(ctx.dt, _autoplay ? _arena.autopilot() : input, _autoplay);
        _siege->audio.play_events(_arena.events, _arena.player);
        _painter.update(_arena, ctx.dt);
        if (_hud.wave_started()) _siege->audio.play("wave");

        // A run that ends shows its result for a moment, then the results screen.
        const bool over = _arena.health <= 0 || (_arena.won() && !_autoplay);
        if (over && _ending < 0 && _from_title) {
            _ending = 0;
            _siege->audio.play(_arena.health > 0 ? "win" : "lose");
        }
        if (_ending >= 0 && (_ending += ctx.dt) > 1.8f) {
            _ending = -100; // hand over once
            int upgrades = 0;
            for (int id = 1; id < int(power_ups.size()); ++id) upgrades += _arena.has_power(id) ? 1 : 0;
            ctx.scenes.push(transition_to(make_results(_siege, {.won = _arena.health > 0, .time = std::min(_arena.elapsed, 90.0f),
                .kills = _arena.kills, .cores = _arena.collected, .upgrades = upgrades}), TransitionKind::Dissolve, .8f));
        }
    }
    void render(SceneContext& ctx) override {
        _display_scale = update_ui_scale(ctx.window, _siege->options, _minimum_size);
        auto& renderer = ctx.renderer;
        if (_grid_coordinates != _power_grid) {
            renderer.set_logical_size(_power_grid ? 0 : 1280, _power_grid ? 0 : 800);
            _grid_coordinates = _power_grid;
        }
        renderer.clear(Color::rgb(12, 20, 28));
        if (_power_grid) {
            _painter.disable_post_process(renderer); // keep the upgrade screen's text crisp
            if (render_power_grid(_arena,ctx.input,renderer,_power_state,_display_scale)) _power_grid=false;
            capture(ctx, _siege->options, ++_frames, _captured);
            return;
        }
        _painter.enable_post_process(renderer);
        _camera.viewport = {1280, 800};
        _camera.offset = {std::clamp(_arena.player.x - 640, 0.0f, 1792.0f), std::clamp(_arena.player.y - 400, 0.0f, 1248.0f)};
        Vec2f ship = _camera.world_to_screen(_arena.player);
#if defined(KIN_EXPERIMENTAL_3D)
        if (_siege->options.view_3d) {
            if (!_painter3d.ready()) _painter3d.init(renderer);
            KIN_PROFILE_SCOPE("example.3d");
            _painter3d.draw(renderer, _arena, {0, 0, 1280, 800});
            ship = _painter3d.world_to_screen(_arena.player, .45f).value_or(ship);
        } else
#endif
        {
            if (!_painter.ready()) _painter.init(renderer, _arena);
            _painter.draw(renderer, _arena, _camera);
        }
        const auto mouse = renderer.window_to_logical(ctx.input.mouse_pos());
        if (!_autoplay) {
            renderer.draw_line(ship, mouse, Color::rgba(88, 171, 169, 35));
        }
        {
            KIN_PROFILE_SCOPE("example.hud"); // also where the frame's sprite batch is first flushed
            int commands = int(_painter.commands());
#if defined(KIN_EXPERIMENTAL_3D)
            if (_siege->options.view_3d) commands = int(_painter3d.stats().draws); // the 3D view's draw calls
#endif
            _hud.render(_arena, renderer, ctx.input, {.paused = _paused, .autoplay = _autoplay, .commands = commands,
                .display_scale = _display_scale, .reticle = !_autoplay, .aim = mouse}, ctx.dt);
        }
        capture(ctx, _siege->options, ++_frames, _captured);
    }
    void write_report(JsonWriter& json) const override {
        json.field("ticks", _arena.ticks).field("enemies", _arena.enemy_count()).field("kills", _arena.kills)
            .field("cores", _arena.collected).field("health", _arena.health).field("shots", u64(_arena.shots.size()))
            .field("commands", u64(_painter.commands())).field("visible_enemies", u64(_painter.visible_enemies())).field("checksum", _arena.checksum()).field("autoplay", _autoplay);
        json.field("lights", u64(_painter.lights())).field("particles", u64(_painter.particles())).field("lit", _painter.lit());
        json.field("sounds", _siege->audio.stats().played_requests);
        json.field("ui_scale", _display_scale);
        json.field("power_grid", _power_grid).field("available_cores", _arena.available_cores());
        json.field("paused", _paused).field("grid_selection", _power_state.selected);
        json.field("width", _siege->options.width).field("height", _siege->options.height);
        json.field("view", _siege->options.view_3d ? "3d" : "2d");
#if defined(KIN_EXPERIMENTAL_3D)
        if (_siege->options.view_3d) {
            const RenderStats3D& s = _painter3d.stats();
            json.field("draws_3d", u64(s.draws)).field("instances_3d", u64(s.instances)).field("triangles_3d", s.triangles)
                .field("drawn_3d", _painter3d.available());
        }
#endif
    }
private:
    std::shared_ptr<Siege> _siege;
    Arena _arena;
    Camera2D _camera;
    ArenaPainter _painter;
#if defined(KIN_EXPERIMENTAL_3D)
    ArenaPainter3D _painter3d;
#endif
    ArenaHud _hud;
    Vec2i _minimum_size{};
    float _display_scale = 1;
    float _ending = -1; // seconds since the run ended; -1 while it runs
    u64 _seed = 7;
    int _frames = 0;
    PowerGridState _power_state;
    bool _autoplay = false, _from_title = false;
    bool _power_grid = false;
    bool _grid_coordinates = false;
    bool _paused = false, _captured = false;
};

// The title: an autoplaying arena behind a dimmed overlay, the logo rising in,
// and a menu driven by keyboard or mouse.
class TitleScene final : public Scene {
public:
    explicit TitleScene(std::shared_ptr<Siege> siege) : _siege(std::move(siege)), _attract(140, 3) {
    }
    std::string_view name() const override { return "Signal Siege Title"; }
    void on_enter(SceneContext&) override { _siege->audio.set_drone(true); }
    void update(SceneContext& ctx) override {
        _siege->audio.update(ctx.dt);
        _time += ctx.dt;
        _attract.step(ctx.dt, _attract.autopilot(), true);
        if (_attract.elapsed > 80) _attract.reset(u64(_time * 1000) + 3);
        _painter.update(_attract, ctx.dt);
    }
    void render(SceneContext& ctx) override {
        _display_scale = update_ui_scale(ctx.window, _siege->options, _minimum_size);
        auto& renderer = ctx.renderer;
        renderer.clear(Color::rgb(12, 20, 28));
        if (!_painter.ready()) _painter.init(renderer, _attract);
        _painter.enable_post_process(renderer);
        _camera.viewport = {1280, 800};
        _camera.offset = {std::clamp(_attract.player.x - 640, 0.0f, 1792.0f), std::clamp(_attract.player.y - 400, 0.0f, 1248.0f)};
        _painter.draw(renderer, _attract, _camera);
        renderer.fill_rect({0, 0, 1280, 800}, Color::rgba(4, 8, 14, 150));

        const auto native = renderer.scoped_native_coordinates();
        const auto output = renderer.output_size();
        const float dpi = _display_scale > 0 ? _display_scale : 1;
        _ui.begin(ctx.input, renderer, ctx.dt);
        const Screen screen{renderer, _ui, dpi, output.x / dpi, output.y / dpi};
        const float y0 = screen.h * .22f + 30 * rise(_time);
        const float alpha = std::clamp(_time / .5f, 0.0f, 1.0f);
        screen.centered(tr("title.name"), y0, 64, with_alpha(teal, alpha));
        screen.centered(tr("title.tagline"), y0 + 84, 16, with_alpha(ink, alpha));

        // Labels from the language shown, which the language item changes.
        const Localization* l10n = active_localization();
        std::string language = l10n ? l10n->locale() : std::string{};
        if (l10n) {
            for (const LanguageInfo& info : l10n->languages()) {
                if (info.locale == l10n->locale()) language = info.name;
            }
        }
        _menu.items = {{.id = "play", .label = tr("title.play")}, {.id = "demo", .label = tr("title.watch")},
                       {.id = "language", .label = tr("title.language", {{"name", language}})},
                       {.id = "quit", .label = tr("title.quit")}};
        const float menu_w = 320;
        _menu.bounds = screen.px({(screen.w - menu_w) * .5f, y0 + 140, menu_w, 4 * 44.0f});
        _menu.row_height = 40 * dpi;
        _menu.row_spacing = 4 * dpi;
        _menu.text_style = screen.style(18, ink);
        const int before = _menu.selected;
        ui2::run(_ui, _menu);
        if (_menu.selected != before) _siege->audio.play("ui_move");
        if (_menu.activated >= 0) activate(ctx, _menu.items[std::size_t(_menu.activated)].id);
        if (_menu.cancelled) ctx.app.quit();

        if (_siege->best && _siege->best->best().time > 0) {
            const RunResult& record = _siege->best->best();
            const std::string best = record.won ? tr("title.best_won", {{"kills", record.kills}})
                                                : tr("title.best", {{"time", clock_text(record.time)}, {"kills", record.kills}});
            screen.centered(best, y0 + 344, 13, gold);
        }
        screen.centered(tr("title.controls"), screen.h - 48, 13, muted);
        _ui.end();
        capture(ctx, _siege->options, ++_frames, _captured);
    }
    void write_report(JsonWriter& json) const override {
        json.field("screen", "title").field("selected", _menu.selected).field("sounds", _siege->audio.stats().played_requests);
    }
private:
    void activate(SceneContext& ctx, std::string_view id) {
        _siege->audio.play("ui_select");
        if (id == "quit") { ctx.app.quit(); return; }
        if (id == "language") { next_language(); return; }
        ctx.scenes.push(transition_to(std::make_unique<ArenaScene>(_siege, id == "demo", true), TransitionKind::Iris, .7f));
    }
    // The next loaded language, kept for the next session.
    void next_language() {
        Localization* l10n = active_localization();
        if (!l10n) return;
        const std::vector<LanguageInfo> languages = l10n->languages();
        if (languages.empty()) return;
        auto current = std::ranges::find(languages, l10n->locale(), &LanguageInfo::locale);
        const std::size_t next = current == languages.end() ? 0 : std::size_t(current - languages.begin() + 1) % languages.size();
        l10n->set_locale(languages[next].locale);
        if (_siege->best) _siege->best->set_locale(l10n->locale());
    }
    std::shared_ptr<Siege> _siege;
    Arena _attract;
    ArenaPainter _painter;
    Camera2D _camera;
    ui2::Context _ui;
    ui2::MenuList _menu{.id = ui2::make_id("title-menu")};
    Vec2i _minimum_size{};
    float _display_scale = 1, _time = 0;
    int _frames = 0;
    bool _captured = false;
};

// The run's outcome, with counters rolling up; Enter retries, Escape returns.
class ResultsScene final : public Scene {
public:
    ResultsScene(std::shared_ptr<Siege> siege, RunResult result) : _siege(std::move(siege)), _result(result) {}
    std::string_view name() const override { return "Signal Siege Results"; }
    void on_enter(SceneContext& ctx) override {
        _new_best = _siege->best && _siege->best->record(_result);
        _siege->audio.set_drone(true);
        ctx.renderer.clear_post_process();
        _rows = {{{.value = _result.time, .speed = 60}, {.value = float(_result.kills), .speed = 160},
                  {.value = float(_result.cores), .speed = 60}, {.value = float(_result.upgrades), .speed = 12}}};
    }
    void update(SceneContext& ctx) override {
        _siege->audio.update(ctx.dt);
        _time += ctx.dt;
        if (_leaving) return;
        if (ctx.input.pressed("accept") || ctx.input.pressed("reset")) retry(ctx);
        else if (ctx.input.pressed("quit")) title(ctx);
    }
    void render(SceneContext& ctx) override {
        const float scale = update_ui_scale(ctx.window, _siege->options, _minimum_size);
        auto& renderer = ctx.renderer;
        const auto native = renderer.scoped_native_coordinates();
        const auto output = renderer.output_size();
        renderer.clear(Color::rgb(9, 14, 21));
        _ui.begin(ctx.input, renderer, ctx.dt);
        const float dpi = scale > 0 ? scale : 1;
        const Screen screen{renderer, _ui, dpi, output.x / dpi, output.y / dpi};
        for (float x = 0; x < screen.w; x += 48) renderer.fill_rect(screen.px({x, 0, 1, screen.h}), Color::rgb(16, 24, 33));
        for (float y = 0; y < screen.h; y += 48) renderer.fill_rect(screen.px({0, y, screen.w, 1}), Color::rgb(16, 24, 33));

        const float y0 = screen.h * .2f + 24 * rise(_time);
        const float alpha = std::clamp(_time / .4f, 0.0f, 1.0f);
        screen.centered(tr(_result.won ? "results.secured" : "results.lost"), y0, 48,
                        with_alpha(_result.won ? teal : Color::rgb(240, 120, 110), alpha));
        if (_new_best) screen.centered(tr("results.new_best"), y0 + 66, 14, with_alpha(gold, .6f + .4f * std::sin(_time * 4)));

        const std::array<std::string, 4> labels{tr("results.time"), tr("results.kills"), tr("results.cores"),
                                                tr("results.upgrades")};
        const float left = screen.w * .5f - 200;
        for (std::size_t i = 0; i < _rows.size(); ++i) {
            ui2::AnimatedValue& row = _rows[i];
            if (_time > .5f + .25f * float(i)) ui2::step_animated_value(row, ctx.dt);
            const float y = y0 + 110 + 44 * float(i);
            screen.text(labels[i], left, y + 6, 14, muted);
            const std::string value = i == 0 ? clock_text(row.display) : std::to_string(int(std::lround(row.display)));
            screen.text(value, left + 400 - screen.width(value, 24), y, 24, ink);
        }

        const float button_y = y0 + 310;
        const auto button = [&](std::string_view id, std::string label, float x) {
            ui2::Button b{.id = ui2::make_id(id), .bounds = screen.px({x, button_y, 180, 44}), .label = std::move(label),
                          .text_style = screen.style(15, ink)};
            ui2::run(_ui, b);
            return b.clicked;
        };
        const bool retry_clicked = button("results-retry", tr("results.retry"), screen.w * .5f - 190);
        const bool title_clicked = button("results-title", tr("results.title"), screen.w * .5f + 10);
        _ui.end();
        if (!_leaving && retry_clicked) retry(ctx);
        if (!_leaving && title_clicked) title(ctx);
        capture(ctx, _siege->options, ++_frames, _captured);
    }
    void write_report(JsonWriter& json) const override {
        json.field("screen", "results").field("won", _result.won).field("kills", _result.kills).field("new_best", _new_best);
    }
private:
    void retry(SceneContext& ctx) {
        _leaving = true;
        _siege->audio.play("ui_select");
        ctx.scenes.push(transition_to(std::make_unique<ArenaScene>(_siege, false, true), TransitionKind::Wipe, .6f));
    }
    void title(SceneContext& ctx) {
        _leaving = true;
        _siege->audio.play("ui_select");
        ctx.scenes.push(transition_to(make_title(_siege), TransitionKind::Crossfade, .6f));
    }
    std::shared_ptr<Siege> _siege;
    RunResult _result;
    ui2::Context _ui;
    std::array<ui2::AnimatedValue, 4> _rows{};
    Vec2i _minimum_size{};
    float _time = 0;
    int _frames = 0;
    bool _new_best = false, _leaving = false, _captured = false;
};

std::unique_ptr<Scene> make_title(std::shared_ptr<Siege> siege) { return std::make_unique<TitleScene>(std::move(siege)); }
std::unique_ptr<Scene> make_results(std::shared_ptr<Siege> siege, RunResult result) {
    return std::make_unique<ResultsScene>(std::move(siege), result);
}

} // namespace

BestRunStore::BestRunStore(std::filesystem::path root)
    : _saves(std::make_unique<SaveStore>(SaveStoreConfig{.game_id = "signal_siege", .game_version = KIN_EXAMPLE_GAME_VERSION, .root_override = std::move(root)})) {
    const SaveLoadResult loaded = _saves->read_settings();
    if (loaded.result.ok) {
        _best.time = static_cast<float>(loaded.payload.number_at("best_time", 0));
        _best.kills = static_cast<int>(loaded.payload.int_at("best_kills", 0));
        _best.won = loaded.payload.bool_at("best_won", false);
        _locale = loaded.payload.string_at("locale");
    }
}

void BestRunStore::set_locale(std::string locale) {
    _locale = std::move(locale);
    save();
}

void BestRunStore::save() {
    _saves->write_settings([&](JsonWriter& json) {
        json.begin_object()
            .field("best_time", static_cast<f64>(_best.time)).field("best_kills", _best.kills).field("best_won", _best.won)
            .field("locale", _locale)
            .end_object();
    });
}

std::filesystem::path siege_language_dir() {
    return content_root() / "lang";
}

std::string power_name(int id) {
    return tr("power." + std::to_string(id) + ".name");
}

std::string power_description(int id) {
    return tr("power." + std::to_string(id) + ".text");
}

bool BestRunStore::record(const RunResult& run) {
    const bool better = (run.won && !_best.won) || (run.won == _best.won &&
        (run.time > _best.time + .01f || (std::abs(run.time - _best.time) <= .01f && run.kills > _best.kills)));
    if (!better) return false;
    _best = run;
    save();
    return true;
}

std::unique_ptr<Scene> make_signal_siege(const Options& options, bool start_in_arena, bool tool_run) {
    auto siege = std::make_shared<Siege>(options, tool_run);
    if (start_in_arena) return std::make_unique<ArenaScene>(std::move(siege), false, false);
    return make_title(std::move(siege));
}

} // namespace examples
