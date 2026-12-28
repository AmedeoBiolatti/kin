# Kin

[![CI](https://github.com/AmedeoBiolatti/kin/actions/workflows/ci.yml/badge.svg)](https://github.com/AmedeoBiolatti/kin/actions/workflows/ci.yml)
[![MIT license](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

**Kin is a C++23 engine for 2D games, desktop apps and experimental 3D games.**
Run the same game in a window or headless. Tests and AI agents can set a seed, send input,
read game state as JSON and capture screenshots.

[Build the starter](#building) · [Explore examples](#demos-and-examples) · [Start a project](#using-kin-in-a-game) · [Test and ship](#test-and-ship) · [Documentation](#documentation)

| ![Signal Siege, a cyan ship dodging enemy fire in a crowded arena](docs/images/signal_siege.png) | ![Bistro, sunlight on a café terrace and cobbled street](docs/images/bistro_start.jpg) | ![Run Observatory, a training dashboard with a run list, loss chart and live events](docs/images/run_observatory.png) |
|:---:|:---:|:---:|
| **[2D games](#2d-games)** | **[3D games](#3d-games-experimental)** | **[Apps and tools](#apps-and-tools)** |

**Windows and Linux** are supported. [Android](docs/android.md), [WebGL2](docs/web.md) and 3D are experimental.
This README tracks `main`. See the [changelog](docs/changelog.md) for changes since [v0.4.0](https://github.com/AmedeoBiolatti/kin/tree/v0.4.0).
APIs can change between minor versions.

## Building

Start with [one playable scene](games/starter/src/main.cpp). It needs no game assets.
Install **Git, CMake 3.22+, Ninja** and a **C++23 compiler**. CMake fetches dependencies on the first configure.

- **Windows** — Use a Visual Studio 2022 developer prompt. For the launch commands below, use Windows paths such as `out\build\dev\bin\starter.exe`.
- **Linux** — Use GCC 13+ or Clang 18+ and install SDL's windowing and audio development packages.

<details>
<summary>Debian and Ubuntu dependencies</summary>

```sh
sudo apt-get update
sudo apt-get install git build-essential cmake ninja-build pkg-config glslc python3 \
    libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev \
    libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols \
    libdecor-0-dev libegl1-mesa-dev libgl1-mesa-dev libgles2-mesa-dev \
    libdrm-dev libgbm-dev libasound2-dev libpulse-dev libpipewire-0.3-dev \
    libdbus-1-dev libudev-dev libibus-1.0-dev
```

</details>

```sh
git clone https://github.com/AmedeoBiolatti/kin.git
cd kin
cmake --preset dev
cmake --build --preset dev --target starter
./out/build/dev/bin/starter
```

Move the green square with the **arrow keys** and press **Esc** to quit.
Now run the same scene without opening a window.

```sh
./out/build/dev/bin/starter --headless --render --frames=10 --seed=7 --report=-
ctest --preset dev -R "^starter-smoke$"
```

Look for `"status": "ok"` in the report. With no input, the square stays at **(304, 164)**.
The [starter](games/starter/src/main.cpp) uses the same position to draw the square and report its coordinates.

```cpp
void render(kin::SceneContext& ctx) override {
    ctx.renderer.clear(kin::Color::rgb(24, 28, 36));
    ctx.renderer.fill_rect(_position, {32, 32}, kin::Color::rgb(110, 210, 170));
}

void write_report(kin::JsonWriter& json) const override {
    json.field("steps", _steps).field("x", _position.x).field("y", _position.y);
}
```

## Demos and examples

The development presets build targets on demand. Reuse `dev` for the [small demos](games).
The [larger examples](examples/README.md) require Python 3 for asset tooling.
Enable them in the same build to play Signal Siege or open Run Observatory.

```sh
cmake --preset dev -DKIN_BUILD_EXAMPLES=ON
cmake --build --preset dev --target signal_siege run_observatory
./out/build/dev/bin/signal_siege
./out/build/dev/bin/run_observatory
```

### 2D games

| ![A campfire and lamps casting shadows at night](docs/images/lighting_demo.png) | ![Planets, moons and an SVG rocket orbiting a star](docs/images/shapes_demo.png) | ![A route through a hex map avoiding mountains and water](docs/images/hex_demo.png) |
|:---:|:---:|:---:|
| [Lights and shadows](games/lighting_demo) | [Vector shapes and SVG](games/shapes_demo) | [Hex pathfinding](games/hex_demo) |

In **[Signal Siege](examples/README.md#signal-siege)**, survive 90 seconds, collect cores and press **U** to spend them on upgrades.
Try `--locale=ja` or `--locale=ar` to see the same interface in [Japanese](docs/images/signal_siege_japanese.png)
or [Arabic](docs/images/signal_siege_arabic.png).

The [2D workshop](examples/2d_workflow/README.md) combines skeletal animation, normal-mapped sprites,
room transitions and Lua tests. [Import tools](docs/importing_2d.md) read Aseprite, Tiled and LDtk projects.

### 3D games (experimental)

Start with [Camp Walk](examples/README.md#camp-walk). It includes a playable level, an animated character
and props you can pick up. Install `glslc` from the Vulkan SDK or your distribution before configuring.
Native 3D needs a working SDL_GPU backend.

```sh
cmake --preset dev-3d -DKIN_BUILD_EXAMPLES=ON
cmake --build --preset dev-3d --target camp_walk
./out/build/dev-3d/bin/camp_walk --graphics=auto
```

Press **E** near supplies to pick them up. Use **F7** to compare [graphics presets](docs/rendering_3d.md#player-graphics-presets).
Follow the [C++ scene](examples/camp_walk/main.cpp) or [Lua range](examples/README.md#lua-3d-range) to see how
`SceneSession3D` loads assets, steps physics and renders the world under a 2D HUD.

| ![Sunlit curtains and banners inside the Sponza atrium](docs/images/sponza_gi.jpg) | ![A brass ring and marble columns reflected in a pool](docs/images/atrium_water.jpg) | ![A warehouse surrounded by stacked crates, barrels and pallets](docs/images/industrial_yard.jpg) |
|:---:|:---:|:---:|
| [Sponza](examples/README.md#sponza-walk) | [Atrium](docs/rendering_3d.md#mirrors-and-portals) | [Industrial Yard](examples/industrial_yard/README.md) |

Inspect a glTF model or edit a material with [live preview](docs/asset_preview.md).
The [rendering guide](docs/rendering_3d.md) covers voxel global illumination, shadow maps, reflections,
volumetric fog and [material graphs](docs/rendering_3d.md#material-graphs).

<sub>The café at the top is Amazon Lumberyard Bistro ([CC BY 4.0](https://creativecommons.org/licenses/by/4.0/)), rendered in Kin in an external benchmark based on ports by Logan Preshaw and John James Gutib. Crytek's Sponza is a separate download from the Khronos glTF Sample Assets. Atrium, Summit, Blockfield and Material Gallery live in [Kin Gallery](https://github.com/AmedeoBiolatti/kin-gallery) (private repository).</sub>

### Apps and tools

| ![A waveform, frame-time plots and a spectrogram](docs/images/charts_demo.jpg) | ![A code editor layout with menus, a file tree and tabs](docs/images/nextcode_look.png) | ![A chat history beside an editable notes pane](docs/images/text_edit_demo.png) |
|:---:|:---:|:---:|
| [Interactive charts](games/charts_demo) | [Editor layout](games/nextcode_look) | [Text editing](games/text_edit_demo) |

[Run Observatory](examples/README.md#run-observatory) uses the same [ui2 widgets](docs/ui.md) as a game HUD
to display 10,000 rows, live charts and an event stream. For a tool that redraws only when something changes,
enable `wait_for_events`. An optional [accessibility bridge](docs/ui.md#accessibility) exposes controls to screen readers.

## Using Kin in a game

Copy [`games/starter`](games/starter/README.md#as-a-standalone-game) into your own repository and point
`KIN_DIR` at a local Kin checkout. Start with `CMakeLists.txt` and `src/main.cpp`.
When you add a `content/` directory, remove `NO_CONTENT` from `kin_game` to include it in the package.

<details>
<summary>Integrate Kin into an existing CMake project</summary>

With Kin checked out beside the game, use this minimal `CMakeLists.txt`.

```cmake
cmake_minimum_required(VERSION 3.22)
project(my_game VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_subdirectory("../kin" kin)
add_executable(my_game src/main.cpp)
target_link_libraries(my_game PRIVATE kin::engine)
kin_game(my_game TITLE "My Game" NO_CONTENT)
```

To fetch a specific release, replace the `add_subdirectory` line with the following block.
For features listed under [Unreleased](docs/changelog.md#unreleased), pin a commit that includes them.

```cmake
include(FetchContent)
FetchContent_Declare(kin
    GIT_REPOSITORY https://github.com/AmedeoBiolatti/kin.git
    GIT_TAG v0.4.0
)
FetchContent_MakeAvailable(kin)
```

As a subproject, Kin leaves its games, examples, benchmarks and engine tests disabled by default.
Use [`kin::find_content_root`](docs/shipping.md#reading-content) to locate assets in development and in a shipped `.kinpak`.

</details>

### Choose what to include

| Your project | Start with |
|---|---|
| A native app with its own loop and 2D drawing | [`kin::renderer2d`](docs/rendering.md#standalone-native-rendering) links only 2D shaders, even in a build that also produces a 3D game. |
| A game using scenes, UI or the [Flecs ECS](docs/ecs_entities.md) | Link `kin::engine`. [Disable unused components](docs/shipping.md#optional-components-and-release-optimization) such as audio, Box2D or Lua to omit their sources and dependencies. |
| A 3D renderer with your own simulation | Enable `KIN_EXPERIMENTAL_3D` and use the [native draw or ECS APIs](docs/rendering_3d.md#choosing-a-native-rendering-path). These paths can run without Jolt or Lua. |
| A 3D game with authored scenes | Use [`SceneSession3D`](docs/rendering_3d.md#owning-a-3d-scene-session) with Jolt and Lua. [Select shader groups](docs/shipping.md#selecting-native-3d-shaders) separately to control package size. |

For example, a native 3D viewer that owns its frame loop can turn off `KIN_ENABLE_SCENE3D_RUNTIME`,
`KIN_ENABLE_PHYSICS3D` and `KIN_ENABLE_SCRIPTING` together. Keep `KIN_BUILD_EXAMPLES` off in that
configuration because Camp Walk and the other 3D examples rely on the scene runtime.

## Test and ship

Games built on `run_scene_app` can expose a [development server](docs/agent_interface.md#server-mode)
with `--server`. A test or agent can advance the simulation, send input and check the result.
See the [workshop scenario](examples/2d_workflow/tests/workshop.json) and [automation guide](docs/automation.md).

Install Python 3.10+ and `glslc` to build and verify a desktop release of Signal Siege.

```sh
cmake --preset ship
cmake --build --preset ship --target signal_siege_verify
```

The [verifier](docs/shipping.md#verifying-a-package) extracts the player archive, checks the files and
runs the game from a read-only installation with a fresh profile. Find the archive and its `.verify.json`
report in `build-ship/packages/`.

To add game-specific checks to the smoke test, declare a [`QUALITY` suite](docs/game_quality.md#a-suite-in-the-game-repository)
in `kin_game`. Use a development build with the render probe enabled for audits.

| What to check | Working example |
|---|---|
| UI overflow, obscured controls and flicker | [Signal Siege's HUD audit](examples/signal_siege/audit.json) exercises two resolutions, two UI scales and multiple locales in an instrumented build. |
| Depth conflicts and missing geometry | [Camp Walk's scene audit](examples/camp_walk/audit.json) moves the camera to look for one-frame disappearances and likely causes of flicker. |
| Visual and performance regressions | [Camp Walk's quality suite](examples/camp_walk/quality.json) specifies cameras, capture frames, a level reload and frame-time and memory budgets. |

[Run audits](docs/game_quality.md#find-defects-without-approved-images) during development.
For release checks, [approve reference images](docs/game_quality.md#approve-references-deliberately) and
[compare builds on the same hardware](docs/game_quality.md#measure-and-compare-releases).
[Distribution tools](docs/shipping.md#staging-a-verified-game) stage verified packages for Windows installers,
Linux desktops and Steam, including incremental updates and rollback archives.

## Documentation

| Topic | Guides |
|---|---|
| Getting started | [Project workflow](docs/project_workflow.md) · [Design principles](docs/manifest.md) · [Build times](docs/build_times.md) · [Changelog](docs/changelog.md) |
| 2D | [Rendering](docs/rendering.md) · [Importing art and maps](docs/importing_2d.md) · [Animation](docs/animation_system.md) · [Skeletons](docs/skeleton_2d.md) · [Physics](docs/physics_2d.md) · [Hex grids](docs/hex_grids.md) |
| 3D | [Rendering](docs/rendering_3d.md) · [Render graphs](docs/render_graph.md) · [glTF](docs/gltf_profile3d.md) · [Physics](docs/physics_3d.md) · [Validation](docs/rendering_validation.md) |
| Gameplay | [Scene flow](docs/scene_flow.md) · [ECS](docs/ecs_entities.md) · [Systems](docs/ecs_systems.md) · [Prefabs](docs/ecs_prefabs.md) · [Saves](docs/saving.md) · [Dialogue](docs/dialogue.md) · [Networking](docs/networking.md) (experimental) |
| UI and devices | [UI](docs/ui.md) · [Input](docs/input.md) · [Localization](docs/localization.md) · [Audio](docs/audio.md) · [Platform services](docs/platform_services.md) |
| Development | [Assets](docs/assets.md) · [Hot reload](docs/hot_reload.md) · [Lua](docs/lua_development.md) · [Python](docs/python_scripting.md) (experimental) · [Background jobs](docs/jobs.md) · [Profiling](docs/profiling.md) |
| Quality and releases | [Testing](docs/testing.md) · [Agent interface](docs/agent_interface.md) · [Determinism](docs/determinism.md) · [Game quality](docs/game_quality.md) · [Diagnostics](docs/game_quality.md#local-diagnostic-bundles) · [Shipping](docs/shipping.md) · [Distribution workflow](docs/shipping.md#reusable-distribution-workflow) |

## Contributing

Issues and pull requests are welcome. Read the [contribution guide](CONTRIBUTING.md) and [Code of Conduct](.github/CODE_OF_CONDUCT.md).

## License

Kin uses the [MIT License](LICENSE). See [third-party notices](docs/third_party_notices.md) for dependency licenses.
