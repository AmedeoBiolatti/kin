# Shipping a game

A game built with kin ships as a folder: the executable, its content packed into
one `.kinpak` archive beside it, and the license texts it must carry.

```text
signal_siege-0.4.0-linux-x86_64/
  signal_siege             (signal_siege.exe on Windows)
  signal_siege.kinpak      the game's content: images, sounds, fonts, text, scripts, data
  licenses/                kin's license and those of the libraries built into it
```

Nothing else is needed. Kin and its libraries are linked into the executable,
the engine's GPU shaders are built into it, and the game finds its content
beside itself whatever folder it is started from. The folder can be zipped,
put in an installer or uploaded as a Steam depot as it is.

## Setting a game up

In CMake, `kin_game` sets up an executable as a game:

```cmake
add_executable(my_game src/main.cpp)
target_link_libraries(my_game PRIVATE kin::engine)
kin_game(my_game TITLE "My Game")   # content/ beside this CMakeLists.txt
```

| Argument | Default | |
|---|---|---|
| `CONTENT <dir>` | `content/` | The game's content folder |
| `IMPORTS <file.json>` | none | Import authoring sources and merge generated native assets with `CONTENT`; see [2D imports](importing_2d.md) |
| `NAME <name>` | the target | Its name beside the executable: `<name>.kinpak` or `<name>/` |
| `TITLE <text>` | the name | The product name in the Windows version info |
| `VERSION <x.y.z>` | the project's | Version info, and the package's name |
| `ICON <file.ico>` | none | The Windows executable's icon |
| `FILES <file>...` | none | More files to ship beside the executable (a readme) |
| `PACK_EXCLUDE <pattern>...` | none | Content files to leave out of the package, besides editor sources ([Packs](#packs)) |
| `COMPRESS_TEXTURES <pattern>=<use>...` | none | Images its pack holds compressed for the GPU ([Compressed textures](#compressed-textures)) |
| `INFO <file>` | none | A game info file (`project.kin`): `TITLE`, `VERSION` and `ICON` default to its `title`, `version` and `icon` |
| `NO_CONTENT` | | The game has no content folder |
| `MANIFEST <file>` | none | Declare [asset roots and dependencies](#asset-manifests-and-cooking) |
| `VERIFY_GPU` | off | Require SDL_GPU during [package verification](#verifying-a-package) |
| `VERIFY_USER_DATA` | off | Exercise the game's save and settings check |
| `REQUIRED_SHADER_GROUPS <group>...` | none | Fail verification if the linked renderer lacks a listed group |
| `VERIFY_STRICT` | off | Fail verification on warnings too |
| `QUALITY <suite.json>` | none | Bind the package to [gameplay checks, visuals and performance budgets](game_quality.md) and require a passing receipt for distribution |

In the game, `find_content_root` finds the content and gives the folder to read
it from:

```cpp
#include <kin/assets/content.hpp>

int main(int argc, char** argv) {
    const std::filesystem::path root = kin::find_content_root(KIN_GAME_CONTENT, argc, argv);
    if (root.empty()) {
        return 1; // logged: where it looked
    }
    kin::AssetManager assets{root};
    kin::Localization l10n;
    l10n.load_directory(root / "lang", errors, &files);
    ...
}
```

`kin_game` also defines `KIN_GAME_TITLE`, `KIN_GAME_VERSION` and
`KIN_GAME_ICON` on the game's target, as string literals, so the game's
`GameInfo` can come from the same place as its package's name:

```cpp
kin::GameInfo game{.id = "my_game", .title = KIN_GAME_TITLE, .version = KIN_GAME_VERSION, .icon = KIN_GAME_ICON};
kin::WindowedAppConfig window = kin::window_config(game, root); // the window's icon from the content
```

A game info's `icon` is a PNG in the content (`icon icon.png`). The window
shows it (`WindowedAppConfig::icon`, read through the content layer, so from
the pack too). With `INFO`, a `.ico` of the same name beside it
(`content/icon.ico`) becomes the Windows executable's icon. Kin Studio writes
that file when it exports.

`KIN_GAME_CONTENT` is defined by `kin_game` on the game's target. The first of
these that exists is used:

1. `--content=<folder or .kinpak>` on the command line, then the `KIN_CONTENT`
   environment variable: to try a pack, or another set of content. Shipping
   builds ignore both, with a warning in the log, as other content brings its
   own scripts. A game that wants players to choose its content sets
   `ContentSearch::allow_override`.
2. The source content folder, in development builds. It is read in place, so
   edits hot-reload ([assets](assets.md#hot-reloading-game-data)). Shipping
   builds leave this out.
3. `<name>.kinpak` beside the executable.
4. `<name>/` beside the executable: the content as loose files.

A pack at `dir/my_game.kinpak` is mounted at `dir/my_game`, so `root` is the
same folder in every case and the game's paths do not change.

Games set up with the older `kin_configure_game_assets(target name)` get all of
this too, with their `assets/` folder as the content.

## Reading content

The engine reads content through one layer that answers from a mounted pack,
or from disk for any other path. Every loader goes through it: `AssetManager`
and `AssetServer`, images, WAV clips, TTF fonts (`load_ttf_font`), language
files, Lua scripts and `require`, themes, sprite, audio and particle catalogs,
tilemaps, prefabs, scenes, dialogue, SVG, LUTs, input maps and game info.

A game reading its own files does the same with `kin/assets/content.hpp`:

| Function | |
|---|---|
| `read_content_file(path)` | The bytes, or nullopt |
| `read_content_text(path)` | The same, with `\r\n` read as `\n` |
| `view_content_file(path)` | The bytes without a copy when packed |
| `content_file_exists`, `content_directory_exists`, `content_file_size` | |
| `list_content_files(dir, recursive)` | The files in a folder, sorted |

`std::ifstream` and `std::filesystem` see only the disk, so they miss a packed
file. Content is read-only: saves and settings go in `user_data_dir(app_id)`
([platform](platform.md#the-users-data)), which is always on disk.

Packed files never change, so hot reload watches nothing in a pack. Paths in a
pack are case-sensitive on every platform. Windows finds `Hero.png` when asked
for `hero.png`, but a pack does not. Kin logs the near miss, which shows the
mistake on the machine where it was made.

## Packs

A `.kinpak` holds a folder's files uncompressed, each aligned to 16 bytes,
with an index and a CRC-32 per file. The game maps it into memory: opening it
reads only the index, and a file costs nothing until it is read. Files and
folders whose names start with `.` are left out, and so are editors' source
files, which no game reads: Blender's `.blend` and its `.blend1` backups,
`.psd`, `.psb`, `.xcf`, `.kra`, `.aseprite`, `.ase`, `.spp`, `.ztl`, `.zpr`,
`.ma`, `.mb` and `.max`. `kin_game(... PACK_EXCLUDE "README.md" "docs/*")`
leaves out more: a pattern with a `/` is matched against the file's path in the
content, one without against its name; `*` is any run of characters and `?` any
one. The same files stay out of a loose `<name>/` folder (`KIN_PACK_CONTENT=OFF`).

`kin_pack` makes and checks them:

```sh
kin_pack create content/ my_game.kinpak   # skipped when the pack is up to date (--force)
kin_pack create content/ my_game.kinpak --exclude "docs/*"   # more files left out
kin_pack create content/ my_game.kinpak --texture "*_normal.png=normal"   # images compressed
kin_pack list my_game.kinpak              # size and path of each file
kin_pack verify my_game.kinpak            # every file against its checksum
kin_pack extract my_game.kinpak out/      # back to a folder
```

### Compressed textures

A 4096 x 4096 PNG takes 85 MB of graphics memory with its mips, and has to be
decoded at every start. Compressed for the GPU it takes a quarter of that, and is
only read. `kin_game` compresses the images you name as it makes the pack:

```cmake
kin_game(my_game COMPRESS_TEXTURES
    "ground/*=keep"             # the first pattern that names a file has it
    "*_albedo.png=colour" "*_normal.png=normal" "*_surface.png=data")
```

| Use | For | Format |
|---|---|---|
| `colour` | Base colour, emission, sprites, with or without alpha | BC7, sRGB |
| `normal` | Tangent-space normal maps whose shader makes z from x and y, as kin's do | BC5 |
| `data` | Roughness, metalness, occlusion, masks; normal maps whose z is read | BC7 |
| `keep` | Files a later pattern would name | As it is |

- **The content stays as it is.** An image keeps its name in the pack, and kin's
  loaders go by what a file holds: models, materials, sprites, `Assets3D` and
  `Assets2D` need no change. Code that makes its own textures reads them with
  `load_texture_image` and `Renderer2D::create_texture`
  ([assets](assets.md#compressed-textures)).
- **Compared with the original.** An image that would show the difference (under
  35 dB) goes in as it is, and the build says so. Images that pack unrelated maps
  in their four channels often do.
- **Only what changed is compressed again.** The results are kept beside the pack,
  in `<pack>.textures/`.
- **Not for images the game reads pixels of** (`load_image`, height maps), nor for
  a game that must run without SDL_GPU: SDL_Renderer has no such textures. Images
  inside `.glb` files stay as they are. Packs for phones and browsers are not
  compressed.
- The pack grows, as a PNG is smaller than its compressed texture.

Packs can also be mounted by hand, for example a mod or a DLC over the base
content:

```cpp
std::string error;
if (auto pack = kin::ContentPack::open(dir / "expansion.kinpak", &error)) {
    kin::mount_content_pack(root / "expansion", std::move(pack));
}
```

## Building a package

The `ship` preset makes a shipping build in `build-ship/`. `<game>_package`
builds the game, packs its content, and archives the folder under
`build-ship/packages/`:

```sh
cmake --preset ship
cmake --build --preset ship --target my_game_package
# build-ship/packages/my_game-1.0.0-linux-x86_64.tar.gz
```

On Windows use the `ship-vs` preset (Visual Studio 2022), or `ship` from a
developer prompt. It makes `my_game-1.0.0-windows-x86_64.zip`.

`ship` leaves kin's 3D engine out. A 3D game uses `ship-3d` (or `ship-3d-vs`),
the same with `KIN_EXPERIMENTAL_3D` on, in `build-ship-3d/`:

```sh
cmake --preset ship-3d
cmake --build --preset ship-3d --target my_game_package
```

### A game in its own project

These presets live in kin's repository. A game with its own CMake project, which
adds kin with `add_subdirectory` or `FetchContent`, needs only `KIN_SHIPPING`
(and `KIN_EXPERIMENTAL_3D` for a 3D game): the rest of what `ship` sets is the
default there, since kin's tests, samples and benchmarks are built only when kin
is the top-level project, and a shipping build strips its package.

```sh
cmake -S . -B build-ship -G Ninja -DCMAKE_BUILD_TYPE=Release -DKIN_SHIPPING=ON -DKIN_EXPERIMENTAL_3D=ON
cmake --build build-ship --target my_game_package
```

With MSVC, `kin_game` puts the game, and the libraries of its own that it links,
on the static runtime kin uses in a shipping build. A library the game links
after calling `kin_game` is not reached: link first, or set
`CMAKE_MSVC_RUNTIME_LIBRARY` to `MultiThreaded$<$<CONFIG:Debug>:Debug>` in the
game's project.

`<game>_content` builds only the pack, beside the executable. `cmake --install
build-ship --component my_game --prefix <dir>` installs the executable, content
and licenses without archiving them; the exporter adds identity and checksum
reports. With `KIN_PACK_CONTENT=OFF` the content ships as a loose
`<name>/` folder instead of a pack.

## Verifying a package

When CMake finds Python 3 on a native Linux or Windows build, each `kin_game`
has a `<game>_verify` target. It builds the package and tests the resulting
archive. The player needs no Python installation. For example, with the
shipping presets configured, run either command.

```sh
cmake --build --preset ship --target signal_siege_verify
cmake --build --preset ship-3d --target camp_walk_verify
```

The verifier extracts the archive into a fresh path with spaces. It checks the
file inventory and SHA-256 hashes, release identity, executable, core license
notices and any adjacent release, size, component, asset and cooking reports.
It checks the contents of the actual pack or loose folder. A missing reference
fails the check and identifies the referring file and field where known.

The target then runs the game from an unrelated directory with a temporary
user profile and a read-only installation. Games must honor Kin's
`run_scene_app` flags for headless rendering, frame count, seed and JSON report.
Verification requires ten frames, a successful shutdown and an unchanged
installation. With image I/O it also captures a PNG and records its hash.
The default uses SDL software rendering. A 3D game needs `VERIFY_GPU` and a
working display and GPU driver. A software Vulkan device under Xvfb works too.

```cmake
kin_game(my_game TITLE "My Game" VERIFY_GPU VERIFY_STRICT
    REQUIRED_SHADER_GROUPS core particles)
```

Declare groups that code needs even when there are no scenes to inspect.
Missing declared groups always fail. Features inferred from packaged scenes
and materials can be optional, so omitted groups warn by default.
`VERIFY_STRICT` also fails on warnings such as missing localization keys,
reported stale lighting, or a test account that bypasses read-only permissions.
Use `VERIFY_USER_DATA` only when the game implements `--check-user-data`,
writes into Kin's user data folder and exits with an error on a failed round
trip. The verifier calls it twice with the same profile. Signal Siege shows
how to implement this check.

The adjacent `<package>.verify.json` contains the archive hash, diagnostics,
shader groups, asset counts and run result. Repackaging clears the old result.
To inspect an existing archive without launching it, use the first command
below. The second runs a **trusted** Linux game under Vulkan validation and
requires the Khronos layer to load without validation errors.

```sh
python3 tools/verify_game.py build-ship-3d/packages/camp_walk-*.tar.gz --strict
python3 tools/verify_game.py build-ship-3d/packages/camp_walk-*.tar.gz --run camp_walk --vulkan-validation --capture --strict
```

For direct checks, pass `--manifest <file>` to include the game's declarations
and repeat `--require-group <name>` for each requirement. Static checks leave
`run` null. A successful launch covers the startup path on that host. Keep
gameplay, visual comparisons, OS baselines and hardware tests in the release suite.

## Staging a verified game

Use the archive and verification report from the same trusted build. Staging
requires a passing runtime check, verifies the archive digest and installed
inventory, and leaves the original files unchanged. Static checks and reference
recordings cannot authorize staging.

```sh
python3 tools/distribute_game.py "$archive" --output out/packages \
  --previous "$previous_archive" --steam-app-id "$app_id" --steam-depot-id "$depot_id"
```

By default the reports sit alongside the archives as `<stem>.verify.json`.
Use `--verification` and `--previous-verification` for explicit paths. Omit
`--previous` for a first release and both Steam flags for other stores.
Each game, version, system and architecture gets a new directory. Existing
releases are never overwritten. The directory includes the unchanged archive,
verification report, unpacked `player/`, `distribution.json` and outer
`SHA256SUMS`. Keep release manifests and their hashes in a trusted channel.

### Desktop and Steam artifacts

- On Linux install the contents of `player/` under `/opt/<target>` or the
  absolute directory supplied with `--linux-prefix`. Install the generated
  `.desktop` file in the user's or system's applications directory.
- For Windows, staging writes an [NSIS](https://nsis.sourceforge.io/Docs/Chapter4.html)
  script. Pass `--installer` with `makensis` on PATH to compile a per-user
  installer with a Start menu shortcut and a version-specific uninstaller.
  To sign and verify the installer on a Windows signing runner, add
  `--sign-thumbprint THUMBPRINT --timestamp-url HTTPS_URL`. The certificate
  must already be in the user's store. [SignTool](https://learn.microsoft.com/en-us/windows/win32/seccrypto/signtool)
  signs with SHA-256 and checks the resulting signature. Use `--makensis`
  and `--signtool` to select tools. Sign individual game binaries before
  packaging if required. Staging preserves the verified executable bytes.
- With both Steam IDs, `steam.vdf` maps only `player/` to one depot in
  [SteamPipe preview mode](https://partner.steamgames.com/doc/sdk/uploading).
  Review the mapping and test the preview with your Steamworks SDK.
  The staging command never uploads a build or sets a live branch.

### Incremental update and rollback

Supplying another verified version for the same game and platform retains its
original archive and proof in `rollback/`. Staging builds a ZIP update and
reconstructs the new installation in a temporary directory to compare every
file with the verified release. The update omits unchanged files, reuses
unchanged assets inside a version-1 Kin pack and removes retired files by
building a fresh installation. To exercise it independently, use the update
name and digest from the trusted `distribution.json` for the new release.

```sh
python3 tools/game_update.py "$previous_archive" "$update" "$new_directory" --sha256 "$update_sha256"
```

The destination must be new. Switch to it after checking the result. To
roll back, redeploy the retained archive. These operations cover installed
content and binaries. Plan save compatibility separately.

### Test a staged installation

On a disposable native host, exercise a trusted staged game before publication.
The smoke check uses the verified renderer. GPU games need a display and a
compatible driver on the host. Include `--user-data` for games
implementing `--check-user-data`.

```sh
python3 tools/check_game_install.py "$staged_directory" --user-data \
  --output out/runs/install/check.json
```

Linux installs into a temporary root and checks the desktop entry, including
`desktop-file-validate` when installed. Windows needs a compiled installer.
It uses [NSIS silent installation and uninstall](https://nsis.sourceforge.io/Docs/Chapter3.html#usageoptions)
with an isolated install directory and checks the actual per-user Start Menu
shortcut. It refuses to overwrite an existing shortcut. Use a disposable
account. Both paths verify launch, installed bytes and preservation of user
data on uninstall. With a previous archive, the check first launches the
old game, rejects a truncated update, retries with the intact update, then
launches the new and previous versions against the same profile.

### Reusable distribution workflow

An independent game's packaging job can upload the archive and its adjacent
`.verify.json` as one artifact, then call
[`game-distribution.yml`](../.github/workflows/game-distribution.yml) from the
same workflow. Pin the workflow and tools to the reviewed Kin revision.

```yaml
jobs:
  distribute:
    needs: verify
    uses: AmedeoBiolatti/kin/.github/workflows/game-distribution.yml@KIN_COMMIT
    with:
      kin-ref: KIN_COMMIT
      artifact: verified-linux
      archive: my_game-1.0.0-linux-x86_64.tar.gz
```

The optional `previous` input names an archive in the same artifact with
its own proof. `installer: true` compiles an unsigned Windows installer.
Set `test-install: true` to exercise the staged artifact on a fresh runner,
and `user-data: true` for the save check. Windows tests need `installer: true`.
Supply `steam-app-id` and `steam-depot-id` together for depot preparation.
Private repositories can pass a read-only `kin-read-token` secret.
The [reusable workflow](https://docs.github.com/en/actions/how-tos/reuse-automations/reuse-workflows)
uploads a distribution artifact for review. Publishing remains a separate step.

## What a shipping build changes

`KIN_SHIPPING=ON`, which the `ship` preset sets, changes these defaults (in a
new build folder):

| | Development | Shipping |
|---|---|---|
| Content | Read from the source folder | Read from beside the executable |
| `--server` (`KIN_ENABLE_AGENT_SERVER`) | Built in | Refused |
| `--probe-render`, `--check-determinism` | Built in | Left out |
| Profiling in Release (`KIN_ENABLE_RELEASE_PROFILING`) | On | Off |
| Content pack | Built on request (`<game>_content`) | Built with the game |
| Log | The console | Also `log.txt` in the game's user data folder (the previous run's is kept as `log.previous.txt`), beside its saves: `kin/<GameInfo::id>`, or `kin/<window title>` without an id. Past 4 MB it goes on in a new `log.txt`, the lines before it in `log.older.txt` |
| `--content`, `KIN_CONTENT` | Used | Ignored |
| `WindowedAppConfig::vsync` unless the game sets it | Off | On |
| Arguments in a web page's address (`?arg=`) | Used | Ignored by kin |
| GPU shaders (`KIN_REQUIRE_GPU_SHADERS`) | Optional | Required: glslc or `KIN_SPIRV_DIR` |
| Windows | Console app, shared runtime | Windowed app, static runtime |
| Linux | | libstdc++ and libgcc linked in |
| Source files' names in the program (`__FILE__`: asserts, log lines) | As the compiler was given them, often with the build machine's folders | `./src/main.cpp`, `kin/engine/...`, `deps/...`. Debug information, packaged apart, keeps the folders on Linux; a Windows PDB has the short names, so give the debugger the source folder |
| Control Flow Guard (Windows) | Off | On, in the game and in what it is built with from source |
| Runtime GLSL compiles (`shader_compiler.hpp`) | With the glslc found at build time, or `KIN_GLSLC` | Only with `KIN_GLSLC` |
| A windowed game that stops on an error or cannot start | Logged | Logged, and told to the player in a message box |

`--headless`, `--seed`, `--frames` and `--report` stay, so a player's bug can
still be replayed from a seed. Code that links `kin::engine` sees `KIN_SHIPPING`
defined in a shipping build, for a game's own developer tools.

## When it goes wrong on a player's machine

`run_scene_app` turns an error that escapes a frame into an orderly stop: a
lost GPU device (a driver reset or update while the game runs) is logged, put
in the run report and ends the game with exit code 1, instead of ending the
process in `std::terminate`. A windowed game that asks for 3D
(`SceneAppConfig::rendering_3d`) and gets no 3D renderer stops before its first
frame in the same way, naming the cause: no Vulkan driver, or a device too old.
One whose 3D is drawn by a software Vulkan driver (llvmpipe, SwiftShader) runs,
with a warning in the log. An error nothing catches is logged before the
process ends.

In a shipping build with a window, the player is also told, in the system's
message box (`show_error_dialog`, `kin/platform/error_dialog.hpp`), with the
log's path when the game keeps a log. Nothing is shown under SDL's dummy or
offscreen video driver, or with `KIN_NO_ERROR_DIALOG=1`: automated runs of a
shipping build set it, as CI's do.

For games using [graphics presets](rendering_3d.md#player-graphics-presets),
call `write_graphics_diagnostics3d(json, selection, renderer, view)` after a
successful draw of the main view. The `kin.graphics3d/1` object records the
request, chosen preset and reason, device limits, output and shading dimensions,
sample counts, filtering and shadow settings. Compare `target_samples` with
`selected_samples` after device limits, `view_samples` after view creation and
`rendered_samples` for the draw. A device can support 4× but lack 2× MSAA.
In that case `sample_fallback` explains a reduction at view creation.
`reductions` lists effects dropped while applying the preset. `inactive` explains
features the renderer left out of that draw. Reading this snapshot needs no
GPU readback or debug profiler.

Camp Walk logs the snapshot on the first successful frame after loading a level
or changing presets. The same snapshot appears in `scenes[0].state.graphics`
in a rendered `--report`. Try `camp_walk --graphics=low` to reproduce a player's
settings. **F7** cycles Auto, Low, Medium and High and saves the choice to the
game's settings. A command-line override alone leaves the saved preference
intact. Headless runs and `--demo` default to Auto regardless of saved settings.

## GPU shaders

The engine's shaders are compiled with glslc and built into it. Without glslc a
development build still works: the GPU backend has no shaders, and kin falls
back to SDL_Renderer. A shipping build stops at configure instead, unless
`KIN_REQUIRE_GPU_SHADERS=OFF` says to ship without them.

glslc comes with the Vulkan SDK, as the `glslc` package on Debian and Ubuntu,
and on Windows also from MSYS2 (`pacman -S mingw-w64-ucrt-x86_64-shaderc`, then
`-DKIN_GLSLC=C:/msys64/ucrt64/bin/glslc.exe`). On a build machine where glslc
does not run, compile the SPIR-V elsewhere (it is the same on every machine)
and point the build at it:

```sh
cmake -DOUTPUT_DIR=$PWD/spirv -P cmake/kin_spirv.cmake   # where glslc runs
cmake --preset ship -DKIN_SPIRV_DIR=$PWD/spirv            # on the build machine
```

### Selecting native 3D shaders

With `KIN_EXPERIMENTAL_3D=ON`, the SDL_GPU backend builds all groups by
default. Set `KIN_GPU_3D_SHADER_GROUPS=core` for the base set, or pass a
quoted CMake list of additions. For example, a game using particles and
ambient occlusion can configure with

```sh
cmake --preset ship -DKIN_EXPERIMENTAL_3D=ON '-DKIN_GPU_3D_SHADER_GROUPS=particles;ao'
```

The base set includes 2D, stock meshes, skinning, morphs, sun shadows,
geometry and surface passes, sky, fog, environment maps, temporal AA and
view output. The following additions control which SPIR-V files are compiled
and embedded. The public C++ API stays the same for every selection.

| Group | Adds |
|---|---|
| `batching` | Merging draws across materials. Ordinary draws still work without it. |
| `lighting` | Local shadows, extended light grid, reflection probes and screen-space reflections |
| `baked` | Lightmaps and baked probes. Includes `lighting`. |
| `gi` | Dynamic global illumination, including its native implementation and area-light tables. Includes `lighting`. |
| `particles` | Native particle and weather rendering, GPU simulation and composition |
| `decals` | Decal projection |
| `clouds` | Volumetric clouds and their shadows |
| `clusters` | GPU cluster culling and occlusion. The CPU can still cut clusters without this group. |
| `ao` | Ambient occlusion |
| `contact` | Contact shadows |
| `post` | Motion blur, depth of field, glow, auto exposure and subsurface scattering |

Combined variants are included only when their groups are present. Pass
the same settings to `cmake/kin_spirv.cmake` when preparing a reduced
offline set. A complete offline set also works with a smaller selection.
Use `Renderer3D::capabilities()` to check availability on the target device.
Use `-DKIN_GPU_3D_SHADER_GROUPS=all` for the full rendering test suite and
samples that exercise all effects.

Without `gi`, the native renderer reports `global_illumination` as unavailable
and renders scenes that request it with their other lighting. With `gi`, the
renderer uploads the area-light lookup tables when it first draws exact emitters.

Without `particles`, CPU particle simulation remains available. The native
renderer skips submitted particles and weather, logs a warning once and
draws the rest of the scene. Creating a GPU particle system returns an error.

Live reflection probes use the `lighting` group. Calling `create_reflection_capture`
and `capture_reflection` leaves HDR file handling and material compilation out of
a static executable unless another feature uses them. To supply custom shaders
without runtime compilation, pass precompiled SPIR-V to `create_material_shader`
or `create_surface_shader`.

For procedural meshes, [`Renderer3D::create_mesh(data)`](rendering_3d.md#meshes)
can omit the mesh builders and their bake-cache support. The renderer still
optimizes shadow indices and can select clusters at draw time.

Set `-DKIN_ENABLE_LIGHTMAP_UV_GENERATION=OFF` to skip fetching, building and
linking xatlas when meshes already have lightmap UVs, the bake includes
`layouts.bin` or the game uses no lightmaps. Scene loading and background
preparation still apply saved layouts.
If a model changes and its saved layout no longer fits, rebuild the bake
before shipping. With generation off, Kin cannot generate a replacement at
runtime. This CPU option defaults to `ON` independently of shader selection.
For example, to keep baked lighting with pregenerated UVs and omit dynamic GI,

```sh
cmake --preset ship -DKIN_EXPERIMENTAL_3D=ON -DKIN_GPU_3D_SHADER_GROUPS=baked -DKIN_ENABLE_LIGHTMAP_UV_GENERATION=OFF
```

New native 3D shipping builds default to `KIN_COMPRESS_3D_SHADERS=ON`.
With Python 3 on the build host, Kin packs each selected shader separately
using Python's standard library. The engine restores its original SPIR-V on
first use and keeps the bytes in memory for later pipeline variants. Checking
which shaders are available does not unpack them. Games need no Python runtime.

Set `-DKIN_COMPRESS_3D_SHADERS=OFF` to keep the shader bytes directly in
the executable and avoid the first-use work and heap storage. This is the
development default and the fallback if Python is unavailable. The setting
also works with `KIN_SPIRV_DIR`. The standalone `kin::renderer2d` target
always uses the ordinary 2D shader table.

### Game shaders

Compile and embed a game's own shaders with the same CMake helpers.

```cmake
kin_compile_glsl(spirv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders" SOURCES shaders/water.frag.glsl)
kin_embed_files(my_game NAME my_game_shader FILES ${spirv})
```

```cpp
#include "my_game_shader.hpp"
const std::span<const unsigned char> spirv = my_game_shader("water.frag.spv"); // empty without glslc
```

Shaders can also be kept in the content as `.spv` files and read with
`read_content_file`.

A 3D game's material graphs (`.kingraph` in its content) are cooked by
`kin_game`, each beside its graph as `<graph>.kingraph.spv` (its parameters'
layout and every variant's SPIR-V: what a game without glslc loads), when glslc
and the `kin_material_graph` tool run where it builds. Android's builds can't
(their tools are Android's): build the game for the desktop first and keep the
cooked files with the content, or a shipping build stops at configure, naming
the graphs. Commit them, or ignore `*.kingraph.spv`, as the game prefers.

## Platforms

**Windows.** The game is a windowed app (no console window) on the static C++
runtime, so players need no Visual C++ redistributable. Its version info comes
from `TITLE` and `VERSION`, and `ICON` sets its icon. Its manifest
(`cmake/kin_windows.manifest`, MSVC builds) makes UTF-8 its narrow text, so
player names and install folders may have any character (Windows 10 1903 on),
and lets it use long paths. The executable is not
code-signed, so SmartScreen warns about it until it is signed or has built up
a reputation.

**Linux.** libstdc++ and libgcc are linked in, and glibc stays shared, so the
oldest system the game runs on has the glibc of the machine that built it: a
build on Ubuntu 24.04 needs glibc 2.38. Build in the
[Steam Runtime SDK](https://gitlab.steamos.cloud/steamrt/sniper/sdk) (sniper,
glibc 2.31) for Steam Deck, Steam's Linux runtime and older distributions. Its
GCC 14 builds kin, but its CMake is too old and it has no glslc, so bring a
CMake (3.22 or newer) and Ninja, and the SPIR-V from `kin_spirv.cmake`:

```sh
cmake -DOUTPUT_DIR=$PWD/spirv -P cmake/kin_spirv.cmake
docker run --rm -v "$PWD:/src" -w /src -e CC=gcc-14 -e CXX=g++-14 \
    registry.gitlab.steamos.cloud/steamrt/sniper/sdk bash -c '
    export PATH=/src/.ci-tools/bin:$PATH    # CMake and Ninja, unpacked here
    cmake --preset ship -DKIN_SPIRV_DIR=/src/spirv
    cmake --build --preset ship --target my_game_package'
```

CI builds Signal Siege this way (`.github/workflows/ci.yml`, `ship-linux`),
checks that it asks for nothing newer than glibc 2.31, and runs it in the
runtime. It builds Camp walk, a 3D game, the same way with `ship-3d`
(`ship-3d-linux`; `kin_spirv.cmake` with `-DKIN_EXPERIMENTAL_3D=ON` compiles the
3D engine's SPIR-V as well), starts it in the runtime, and draws it on Mesa's
software Vulkan driver under Vulkan's validation layer. `ship-3d-windows`
packages it for Windows, and `own-project` builds the starter as a game in its
own project, for players, on Linux and with MSVC.

**Steam.** The package's folder is a depot as it is: the executable, its pack
and `licenses/`, and with `kin_game(... STEAM_REDIST <dir>)` Steam's API library.
Achievements, the overlay, rich presence and the rest are in
[platform services](platform_services.md).

## Licenses

`licenses/` holds kin's license, a copy of
[third-party notices](third_party_notices.md), and the license text of each
library linked into the game. Those texts come from the dependencies' sources.
If a dependency moves a license file, configuring fails and names it.

## Not yet

- Compressed or encrypted packs (images and sounds are already compressed; a
  pack only gathers them).
- A pack appended to the executable, for a single-file game.
- macOS bundles.

## Optional components and release optimization

The existing `ship`, `ship-vs`, `ship-3d`, `ship-3d-vs`, `2d` and `3d` presets
retain their roles. The `desktop-*`, `hex-*` and `signal-siege-*` presets offer
explicit component, renderer, size and profiling configurations; they are not
`KIN_SHIPPING` builds (`desktop-size`, `hex-size` and `signal-siege-size` are
the smallest). Each build has one component
selection; the generated `kin/components.hpp` exposes `KIN_HAS_*` and
`kin::components` constants. Disabled scripting, physics and audio omit their
sources, external dependencies and owned tests. `KIN_EXPERIMENTAL_3D` requires
a GPU-capable renderer. Native ECS rendering works without Jolt or Lua when
`KIN_ENABLE_SCENE3D_RUNTIME` is off. The scene-session runtime requires both.
`KIN_ENABLE_SCENE_SERVER` controls the server component and honors the existing
`KIN_ENABLE_AGENT_SERVER` option as its default.
`KIN_ENABLE_DEVELOPMENT` builds development sessions (`--dev`, safe live
reload; [hot reload](hot_reload.md)); shipping builds turn it off.

`kin::engine` remains the umbrella target. Narrow consumers can link
[`kin::renderer2d`](rendering.md#standalone-native-rendering), `kin::audio`,
`kin::physics` or `kin::scripting`. ECS, rendering and scene adapters are
separate targets (`kin::audio_ecs`, `kin::physics_ecs`, `kin::physics_render`,
`kin::scripting_scenes`). With experimental 3D, `kin::engine` provides the
native frame driver and additive scene loader. `kin::scene3d_runtime` adds
the owning scripted session. See [audio](audio.md) and [scripting](scripting.md).

The static linker can omit the glTF importer and 3D asset loaders when a game
draws procedural meshes or models built in memory. Running `SceneFrame3D` and
calling `register_render3d_components` also leave those loaders out. Loading
models, loading external clip libraries or resolving authored asset references
brings the corresponding code into the executable. This works with the default
link settings and does not change which sources Kin compiles into its archive.
Native hosts can also [omit animation from rigid frames](rendering_3d.md#frames-without-animation)
and [register only the 3D components they edit](rendering_3d.md#selective-3d-registration).

Release options are explicit:

- `KIN_ENABLE_LTO`: interprocedural optimization across engine and dependencies.
- `KIN_ENABLE_SIZE_OPTIMIZATIONS`: function/data sections and linker garbage collection.
- `KIN_PACKAGE_STRIP`: strip the staged copy, preserving build binaries.
- `KIN_PACKAGE_DEBUG_SYMBOLS`: retain matching DWARF/PDB artifacts in a separate symbols ZIP.
- `KIN_PGO_MODE=off|generate|use`: optional GNU/Clang profile training; instrumented
  training binaries cannot be packaged. `tools/pgo_profiles.py` manages profiles
  and `tools/train_signal_siege_pgo.py` supplies a repeatable training workload.

`tools/audit_release_build.py` checks actual GNU/Clang Ninja compile/link commands.
`tools/compare_package_sizes.py` compares the generated `.size.json` reports.
Each export includes `release.json`, `SHA256SUMS` and player instructions;
JSON sidecars and the separate symbols archive are bound to the exact player
archive hash. Canonical `kin_game` exports retain Linux `.tar.gz` and Windows
`.zip` naming; the explicit desktop-v1 qualification presets use ZIPs on both.

## Asset manifests and cooking

Pass `MANIFEST <file>` to `kin_game` to audit explicit roots, dynamic content
groups and discovered dependencies. `<game>_asset_report` reports reachable,
candidate and uncertain files; it never removes files. The same report verifies
the installed content, including bytes extracted from its `.kinpak`.

With `"discover_dependencies": true` in the manifest, the asset report follows
scene and prefab references, including overrides, material parents, variants and texture
parameters, external glTF and GLB files, animator assets, collider meshes and
baked lighting pages and probes. Package verification always scans recognized
formats, even without a manifest. It rejects missing material parents, unknown
parent variants, cycles and chains longer than 16 files including the child.
It also checks referenced material SPIR-V
and cooked graph headers. A cooked graph can ship without its source.
Custom fields, scripts and paths built in code still need explicit declarations.
Incomplete declarations keep uncertain files and do not fail verification.

`KIN_ENABLE_ASSET_COOKING=ON` requires an explicit manifest. It minifies known
Kin JSON formats without changing tokens, recompresses PNGs only when smaller,
and copies other content unchanged. It verifies cached results and refreshes
cooking at export. All content is retained, including unknown/manual dependencies.
Signal Siege's manifest is in `examples/signal_siege/assets.manifest.json` and
covers the canonical `examples/content` tree. Font subsets and their license
notices live in that tree under `lang/fonts`; no system-font discovery is needed.

## Additional desktop qualification

The `signal-siege-release-linux` and `signal-siege-release-windows` presets
opt into `release/desktop-v1.json`, compiler checks, symbols, cooking and a
relocated/read-only installation acceptance suite. The Linux profile targets
Ubuntu 24.04 x86-64 with GCC 13; it is additional to the older Steam Runtime
baseline above and does not replace it. Windows retains the shipping build's
static MSVC runtime.

`tools/accept_desktop_release.py` verifies the player ZIP and its hash-bound
reports, debug symbols, content pack, fonts, architecture/ABI, six scenarios,
four locales and user settings persistence. `--smoke-only` measures ABI but
explicitly does not qualify the artifact for release. The automated jobs are in
`.github/workflows/desktop-release.yml`; Windows client and physical GPU/audio
qualification remain separate checks.

## Publishing a release

`.github/workflows/release.yml` runs when a `vMAJOR.MINOR.PATCH` tag is pushed.
The tag must match `project(kin VERSION ...)` and point at the commit being
tested. Finalize the version and changelog before tagging. A manual workflow
run must also select that version tag; running it on a branch is rejected.

Publication waits for the complete CI matrix and desktop acceptance workflow,
including the fresh Linux software/GPU and Windows runtime jobs. It downloads
their artifacts from the same workflow run and never rebuilds the accepted
players. `tools/prepare_release.py` verifies the source revision, version,
clean-source identity, package hashes, symbol binding, compiler audit and
acceptance reports before collecting the upload directory.

The GitHub release contains the validated Signal Siege sample players for
Linux and Windows, their matching symbols and component/asset/cooking/size
reports, acceptance reports, `release-manifest.json` and an outer `SHA256SUMS`.
These desktop-v1 Linux players require Ubuntu 24.04 or newer; they do not replace
the separate Steam Runtime compatibility build. This workflow publishes sample
game packages, not an engine SDK or Android/WebAssembly exports. Automated
acceptance does not substitute for the physical GPU/audio checks above.

For a local review of downloaded workflow artifacts:

```sh
python3 tools/prepare_release.py --check-tag v0.2.7 --revision <tag-commit> \
    --incoming incoming --output publish
```

The output directory must be empty. Assets are uploaded to a draft release and
made public only after the upload succeeds. Existing GitHub releases are not
overwritten; if publication fails after creating a draft, inspect its assets and
recover explicitly rather than replacing published files automatically.
