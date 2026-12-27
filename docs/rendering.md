# Rendering And Sprites

## Standalone native rendering

For a native application that owns its frame loop and uses `App`, `Window`
and `Renderer2D`, link the standalone renderer.

```cmake
target_link_libraries(my_app PRIVATE kin::renderer2d)
```

It uses the configured native backends and image support. It links the 2D
shaders only, even when another executable in the same build uses 3D.
You can add standalone components such as `kin::audio` or `kin::physics`.
Sprite catalogues work with textures you supply. Use `kin::engine` for loading
through the asset manager, the ECS, UI, 3D or WebGL2. Select one renderer library
per executable. Both native targets reuse the compiled platform and rendering
code. Each builds its own backend, factory and shader lookup. The experimental
Vulkan bridge uses a different device layout and builds separate objects.

Both native targets can upload in-memory textures and save screenshots without
linking SDL_image into the executable. Screenshots use SDL's PNG writer and
still require `KIN_ENABLE_IMAGE_IO`. For KTX2 or DDS data alone, use
`decode_compressed_image` and `create_texture_compressed`. The general
`decode_texture_image` and `load_texture_image` functions also bring in the
ordinary image decoders when enabled.

## Normal-mapped sprites

Normal-mapped sprites are lit per pixel ("forward" lighting): Lambert diffuse,
Blinn-Phong specular, point and directional lights, receiver masks, light shapes
and the same polygon occluders as light maps, in linear light, alpha kept.
Albedo and light colours are sRGB; normal and specular maps are data. Normals
encode +X right, +Y down, +Z toward the viewer.

For scenes, use `kin/ecs/normal_sprite2d.hpp`:

```cpp
world.entity("lighting").set(kin::SceneLighting{
    .ambient = kin::Color::rgb(40, 44, 64), .forward_sprites = true});
world.entity("sun").set(kin::DirectionalLight2D{.direction = {-.3f, -.5f}, .elevation = 1});
actor.set(kin::NormalSpriteRenderer2D{
    .albedo_asset = {"images/hero.png"}, .normal_asset = {"images/hero_n.png"},
    .specular_asset = {"images/hero_s.png"}, .specular_strength = .3f});
```

Assets2D binds the images (`albedo`, `normal`, `specular`; set them yourself
from C++ otherwise). Normal sprites go through the render queue with the other
renderers: sorted, culled, placed by their entity's transform, clipped, flipped,
from atlas source regions. source_pos/source_size are reflected for scene files;
C++ uses `source`. Maps share normalized atlas UVs and may have different
resolutions. A missing normal map is a flat surface; specular strength defaults
to zero. The specular map's red channel scales the highlight; `shininess`
narrows it. Prefab instances share their prefab's NormalSpriteRenderer2D.

The scene's SceneLighting is its first enabled one, for light maps and forward
lighting alike: with `forward_sprites` there is no light map, normal sprites are
lit by its ambient and lights, and other renderers stay unlit; without it, normal
sprites draw unlit for the light map to shade. Sprites on the UI layer and above
are always unlit. Point lights are LightComponents (`height` above the sprites,
`mask`), their shapes' images too (Assets2D binds those only for forward
lighting). Directional lights (DirectionalLight2D) shine from `direction`,
turned with their entity, at `elevation`. Only intersecting light/receiver mask
bits contribute. LightOccluders stop both; a soft light's shadows come from the
same four points around it as in light maps. Intensity is capped at
`max_light_intensity` (4), as in light maps. A light with values that can't be
used (not finite, no radius, negative intensity) is skipped; a negative
`shadow_softness` is a sharp light. At most 256 lights light a sprite.

The lights are gathered once per collect, not per sprite, and kept while they
stay the same. On SDL_GPU (`normal_lighting2d_gpu_supported()`), the
`NormalSprite2D` built-in shader lights each fragment: `pack_surface_lights2d()`
packs the lights, shadow quads and light shapes into one storage buffer that
every sprite drawn with them shares (up to 32 MiB), and `draw_normal_sprite2d_gpu()`
draws a sprite with it. Material images are raw UNORM textures, so normal data
does not depend on the colour space. Receiver masks keep all 32 bits.

Elsewhere `shade_normal_sprite2d()` shades the sprite on the CPU at source
resolution (up to 4 million pixels), the reference the GPU path is tested
against; scenes keep each entity's result until its material, placement or
lights change. Moving large sprites or lights is expensive there: it is not a
deferred renderer. Use shade_normal_sprite2d directly to bake lit images.

The experimental [WebGL2 browser target](web.md) implements a subset of this API;
its capabilities and build instructions are documented separately.

3D views drawn inside the 2D frame, experimental, have a page of their own:
[3D rendering](rendering_3d.md).

## Sprite References

ECS rendering uses sprite references instead of storing concrete sprite/texture
data in components.

```cpp
kin::SpriteCatalog catalog;
catalog.set_texture("actors", "actors.png", texture);
catalog.add_sheet({
    .id = "actors.sheet",
    .texture_id = "actors",
    .grid = {.tile_w = 16, .tile_h = 16},
});
catalog.add_sheet_sprite("hero.walk.0", "actors.sheet", 0);

entity.set(kin::SpriteRenderer{
    .sprite = catalog.ref("hero.walk.0"),
});
```

The reference chain is:

```text
SpriteRenderer -> SpriteRef(sprite id)
SpriteCatalog -> SpriteDefinition
SpriteDefinition -> texture_id or sheet_id + frame
SpriteSheetDefinition -> texture_id + grid
TextureAssetRef -> asset path + loaded Texture
```

Concrete `Sprite` values still exist for low-level rendering and UI image
helpers, but ECS/editor-facing rendering should prefer ids.

## Layers And Placement

ECS sprite rendering composes placement in this order:

```text
anchor = world_transform(catalog_sprite.offset + SpriteRenderer.offset)
top_left = anchor - pivot * final_size * |world scale|
rotation = world rotation + SpriteRenderer.rotation, about the anchor
```

`final_size` uses `SpriteRenderer.size` when set, otherwise the catalog sprite
size. `pivot` uses `SpriteRenderer.pivot` when it is non-negative, otherwise the
catalog sprite pivot. With an unturned, unscaled entity the anchor is its
position plus the offsets.

### Mirroring

`SpriteRenderer::flip_x` and `flip_y` (and `TextureRenderer`'s) mirror the
image left-right and upside down about its pivot, which stays put: a hero with
its pivot at its feet turns to face left on the spot. A negative world scale on
an axis mirrors it the same way, and a flag and a negative scale on the same
axis cancel out. The flags are animatable (`SpriteRenderer.flip_x`, ...).

```cpp
hero.get_mut<kin::SpriteRenderer>()->flip_x = velocity.x < 0.0f; // face where it walks
```

Below the ECS, `kin::Flip` (`None`, `X`, `Y`, `XY`) is the last argument of
`Renderer2D::draw_texture` / `draw_sprite`, of `RenderQueue::draw_texture`,
`draw_sprite` and `draw_texture_region`, and a field of `SpriteInstance`: the
image is mirrored within `dest`, then turned about the pivot. Backends see a
flipped draw as a source rectangle read from the far side (`kin::mirrored()`:
a negative width or height), so it batches with unflipped sprites of the same
texture; the SDL renderer's unbatched path turns it into `SDL_FlipMode`.

Named layer helpers keep ordering stable:

```cpp
renderer.layer = kin::layer_value(kin::RenderLayer::Actors, 5);
renderer.y_sort = true;
renderer.sort_y_offset = 12.0f;
```

Catalogs can be saved as `.kinsprites` text assets:

```text
texture actors actors.png
sheet actors.sheet actors 16 16 0 0
sheet_sprite hero.walk.0 actors.sheet 0 24 24 0.5 1 0 0
sprite hero.icon actors 0 0 16 16 24 24 0.5 1 0 0
animation hero.walk loop 10 hero.walk.0 hero.walk.1 hero.walk.2*2 hero.walk.3
```

Use `save_sprite_catalog(...)` and `load_sprite_catalog(...)` for roundtrips;
`parse_sprite_catalog(text, out, error)` and `serialize_sprite_catalog(...)`
work on the text (an editor's), and `remove(...)`, `remove_animation(...)`,
`remove_sheet(...)` and `remove_texture(...)` change a catalog in code.

### Sprite animations

An `animation` line names the catalog's sprites shown in turn: its id, what
it does at its end (`loop`: again; `once`: its last frame stays; `pingpong`:
back to its first, and on), its frames a second, then its frames, each a
sprite, held longer with `*` (`hero.walk.2*2` shows for two frames).
`sprite_animation_frame(animation, time)` says which frame shows `time`
seconds in, and `sprite_animation_length(animation)` how long it plays before
it starts again.

`SpriteAnimator` plays one on an entity, setting its `SpriteRenderer`'s sprite
to the frame it is on (`kin/ecs/sprite_animator.hpp`):

```cpp
hero.set(kin::SpriteRenderer{.asset = {"sprites/hero.kinsprites"}});
hero.set(kin::SpriteAnimator{.animation = "hero.walk"});
// each frame: another animation named starts from its first frame
hero.get_mut<kin::SpriteAnimator>()->animation = moving ? "hero.walk" : "hero.idle";
kin::update_sprite_animators(world, dt);
```

`speed` scales its time, `playing = false` holds it on its frame, and `time = 0`
plays it again; `frame` and `finished` (a `once` animation played through) say
where it is. Instances of a prefab each get their own animator. For blending,
state machines and events on frames, see the [animation system](animation_system.md).
The renderer-backed load overload can create textures from image assets:

```cpp
kin::SpriteCatalog catalog = kin::load_sprite_catalog(assets, renderer, "hero.kinsprites");
```

## Transforms And Cameras

### Entities and the flecs hierarchy

`Transform2D` places an entity relative to its parent (flecs `ChildOf`), or to
the world without one: scaled (`scale`, per axis), then turned (`rotation`, in
degrees, clockwise), then moved to `pos`. `WorldRenderState::propagate_transforms()`
composes them into `WorldTransform` through a cached flecs `cascade` query, so
parents are done before their children and each table (one parent) is a tight
loop:

```cpp
kin::EcsEntity ship = world.entity("ship").set(kin::Transform2D{.pos = {100, 100}, .rotation = 30});
kin::EcsEntity turret = world.entity("turret").set(kin::Transform2D{.pos = {12, 0}});
turret.child_of(ship);   // turret sits 12 units along the ship's nose, turned with it
```

Renderer offsets and sizes, line ends and rectangles go through the entity's
world transform. A turned parent's scale stays along the child's own axes (no
shear), and a negative scale draws a sprite at its size, unmirrored.
`kin::world_transform(entity)` composes the chain on demand when no
`WorldRenderState` has run; `kin::compose(parent, child)` is one step.

### Drawing through a transform

`Renderer2D::push_transform(m)` / `pop_transform()` / `scoped_transform(m)`
map everything drawn until the pop by `m` (a `kin::Affine2`), then by any
transform pushed before it. Shapes are transformed as if drawn and then moved,
turned and scaled: a line or an outline one unit wide grows with the scale.
The vertices are mapped on the CPU, so draws keep batching across transform
changes; sprite batches stay instanced under rotation and even scale.
Viewports, clips, `capture_backdrop` and `read_rgba` stay in untransformed
coordinates. A render target starts untransformed and the transform returns
when it is popped; layers keep it. Both backends support it
(`capabilities().transforms`).

```cpp
{
    const auto spin = renderer.scoped_transform(kin::Affine2::translation(center) *
                                                kin::Affine2::rotation(angle) *
                                                kin::Affine2::translation({-center.x, -center.y}));
    draw_dial(renderer);
}
```

### Cameras

`Camera2D` has `zoom` (screen units per world unit) and `rotation` (degrees,
clockwise: the camera turns, so the world turns the other way), both about the
viewport's centre. `center()` and `look_at(world)` move it by that point;
`offset` is still the world point at the top-left corner of an unzoomed,
unturned camera. `view_transform()` is world to screen as an `Affine2`;
`world_to_screen`, `screen_to_world` and `visible_rect` (the box around what is
shown, for culling) follow zoom and rotation.

A `RenderQueue` flushed with a `RenderView` whose camera zooms or turns draws
through `view_transform()`; one that only moves shifts each command as before.
Output-pixel commands and `Text` / `Custom` callbacks draw without the camera
either way: draw world coordinates in a callback with
`renderer.scoped_transform(camera.view_transform())`.

#### A camera in the scene

`kin::CameraComponent` (`kin/ecs/camera.hpp`) makes an entity a camera: it
looks at where its entity is and turns as it turns, `zoom` times as big. Put it
on a child of the player and it follows the player. `EcsScene` draws through
the first `current` one when its config has no `camera_callback`
(`scene_cameras`, on by default). Its viewport is `view_size`, or the window's
size in points when that is zero. With `limited` it shows nothing past
`limit_min`..`limit_max`: it stops at a level's edges while its entity goes on.
`smoothing` (seconds) makes it catch its entity up gradually: call
`update_cameras(world, dt)` each frame for that.

```cpp
follow.child_of(player).set(kin::CameraComponent{.zoom = 2.0f, .smoothing = 0.2f});
kin::update_cameras(world, dt);
const std::optional<kin::Camera2D> camera = kin::scene_camera(world, {1280, 720}); // to map the mouse, say
```

Scene files describe it, so editors place and change it.

How it follows its entity, zooms and shakes (all in `update_cameras`):
- **`dead_zone`:** a box, centred on what the camera looks at, that its entity
  moves about in without the camera following. The camera moves only as far
  as keeps the entity inside it. An axis of 0 follows exactly.
- **`look_ahead`:** how far ahead it looks the way its entity moves, along
  each axis: the entity's motion over `look_ahead_time` seconds, no further.
  The lead eases in and out, so turning round does not jerk the view.
- **`zoom_smoothing`:** a change of `zoom` takes about that long, eased in
  proportion (1 to 2 takes as long as 2 to 4).
- **Shake:** `shake_camera(world, trauma)` adds trauma, 0 to 1, to the current
  cameras (`shake_camera(entity, trauma)` to one); it wears off by
  `shake_decay` a second. The camera moves by up to `shake_strength` points
  times the trauma squared, without turning, so a small knock barely shows
  and a big one throws it about. It jitters
  `shake_frequency` times a second along smooth noise, the same each run. The
  shake goes on top of the limits.

```cpp
follow.set(kin::CameraComponent{.smoothing = 0.15f, .dead_zone = {80, 120}, .look_ahead = {160, 0}});
kin::shake_camera(world, 0.4f); // a hard landing
kin::update_cameras(world, dt);
```

Scripts shake it with `camera.shake(trauma)` ([scripting](scripting.md)).

#### Parallax layers

A `kin::Parallax` on an entity makes it, and every entity under it, a layer
further away than the world (a background) or nearer (a foreground): it moves
`factor` as much as the world does as the camera moves (`0.5`: half as much;
`0`: fixed on the screen; above `1`: nearer). It is where the scene places it
when the camera looks at `anchor`, and shifted by `(centre - anchor) * (1 -
factor)` otherwise (`parallax_shift`). `repeat` draws its own sprite, texture,
rectangle or shape again every so many points along each axis, over the view, so a
strip `repeat.x` wide goes on for ever; `scroll` moves it by itself, points a
second (call `update_parallax(world, dt)` each step).

```json
{"id": "hills", "name": "Hills", "components": {
  "Transform2D": {"pos": {"x": 640, "y": 300}},
  "TextureRenderer": {"asset": "images/hills.png"},
  "Parallax": {"factor": {"x": 0.3, "y": 0.6}, "anchor": {"x": 640, "y": 360}, "repeat": {"x": 1280, "y": 0}}}}
```

`EcsScene` shifts layers from its camera's centre (the screen's without one);
an editor's view (`set_view_camera`) draws them where they are placed. The
shift is in their `WorldTransform` (marked `parallax`), so what is drawn under
a layer is drawn each frame, never from the static cache.
`WorldRenderState::set_parallax_view` sets the centre for code drawing a world
itself.

## Shapes

![The shapes demo: an orrery of planets with night sides, moons and an SVG rocket around a star, and a telescope following the rocket](images/shapes_demo.png)

Vector shapes are drawn anti-aliased, crisp at any zoom or turn, two ways:

- **Primitives** (circles, ellipses, rounded and sharp rectangles, capsules)
  are drawn whole on SDL_GPU: one quad each, the outline computed per pixel
  from its distance, fill and stroke together.
- **Everything else** is tessellated into triangles: each outline gets a thin
  soft edge whose vertices carry their distance past it, faded by the shape
  shader.

Both are solid up to the outline and fade out over the half screen pixel past
it ([Shape edges](#shape-edges)). The SDL_Renderer fallback tessellates
primitives too, pulls soft edges in to half a pixel on the CPU (a whole one on
SDL's software driver) and fades them with vertex alpha.

### Drawing as you go

```cpp
renderer.fill_circle({100, 100}, 20, kin::colors::white);
renderer.draw_circle({100, 100}, 24, accent, 2.0f);
renderer.draw_line(a, b, accent, 4.0f, kin::LineCap::Round);
renderer.draw_polyline(points, ink, {.width = 3, .join = kin::LineJoin::Round});
renderer.draw_arc(center, 30, -90, 45, gold, {.width = 6, .cap = kin::LineCap::Round});
renderer.fill_path(kin::Path::star(center, 20, 8, 5), gold);
```

Also `fill_ellipse`, `draw_ellipse`, `fill_polygon`, `draw_polygon`,
`fill_pie` and `stroke_path`. Circles, ellipses, `fill_rounded_rect`,
`draw_rounded_rect` and `draw_line` with a width are primitives: cheap to draw
as you go. The rest tessellate each call; for those drawn every frame, make a
mesh once instead.

### Paths

`kin::Path` holds lines, quadratic and cubic curves, SVG arcs and closes, with
helpers for rectangles, rounded rectangles, circles, ellipses, polygons,
polylines, arcs, pies, regular polygons and stars. `Path::parse_svg("M0 0 L10 0
...")` reads SVG path data, every command; `to_svg()` writes it. Curves are
flattened to a tolerance (a quarter unit by default) with as few segments as
that allows.

Fills take SVG's `NonZero` and `EvenOdd` rules, holes and islands included
(subpaths that cross each other are each filled whole). Strokes have a width,
`Miter` (with `miter_limit`), `Round` or `Bevel` joins, and `Butt`, `Round` or
`Square` caps; a zero-length subpath under a round or square cap is a dot.

### Composing shapes

A `kin::Shape` is a list of elements, each a path with a fill, a stroke, a
transform and an id. Shapes are made of shapes: `add(other, transform)` places
another shape's elements.

```cpp
kin::Shape wheel;
wheel.fill(kin::Path::circle({0, 0}, 10), tyre)
     .fill(kin::Path::circle({0, 0}, 4), hub);
kin::Shape cart;
cart.fill_and_stroke(kin::Path::rounded_rect({-30, -20, 60, 24}, 4), paint, ink, {.width = 2})
    .add(wheel, kin::Affine2::translation({-18, 6}))
    .add(wheel, kin::Affine2::translation({18, 6}));

const kin::ShapeMesh mesh = cart.mesh();          // tessellate once
renderer.draw_shape(mesh, kin::Affine2::translation(pos) * kin::Affine2::rotation(angle), tint);
```

`ShapeBuildOptions` sets the curve tolerance and the soft edge's width in shape
units (2 by default, enough for drawing down to a quarter size; the fade stays
half a pixel wide however large the mesh is drawn). `ShapeMesh::append(mesh,
transform)` merges meshes into one. Stroke widths scale with their element's
transform, as in SVG.

A path made by `Path::rect`, `rounded_rect`, `circle` or `ellipse` (and SVG's
`<rect>`, `<circle>` and `<ellipse>`) remembers it (`Path::primitive()`), and
`Shape::mesh` keeps such an element as a primitive, in paint order with the
triangles (`ShapeMesh::runs`). Two strokes stay triangles: a bevelled sharp
corner, and an ellipse's stroke thicker than half its smaller radius (its
distance is estimated, close only near the outline). `write_svg` writes
primitives back as `<rect>`, `<circle>` and `<ellipse>`.

### Shape edges

Every vector shape, tessellated or primitive, filled or stroked, is solid up
to its outline and fades from half coverage to none over the half pixel past
it. For the pixels outside the outline that is exact coverage, what Cairo,
Skia and browsers draw; the half pixel inside the outline is solid, an eighth
of a pixel of extra ink along each edge at most. In return two shapes that
share an edge never show a seam: each is solid up to it. The CPU paths (the
GPU backend without its shape shader, SDL_Renderer) cannot start the fade at
half on the outline's vertices, which the inside shares, and fade from whole
to none over the half pixel instead: a quarter of a pixel of extra ink. SDL's
software driver keeps a whole pixel: its triangles snap their corners to half
pixels, too coarse for a half pixel band.

Until November 2026 the fade was a whole pixel wide and started whole at the
outline: every shape half a pixel larger all round, so heavier the smaller it
was drawn. Measured against exact coverage (the same shapes drawn 8 times
larger and averaged down 8 x 8):

| | whole pixel past (before) | half pixel past (now) | exact |
|---|---|---|---|
| ink of text, 10 px em | 2.4x | 1.4x | 1x |
| ink of text, 45 px em | 1.37x | 1.09x | 1x |
| a 1 px line, drawn as | 2.0 px | 1.2 px | 1.05 px |
| a dot of 2 px radius, area | 1.43x | 1.01x | 1x |
| two opaque shapes sharing an edge, darkest pixel on it (1: no seam) | 1.0 | 1.0 | 0.77 |
| two half-transparent shapes sharing an edge (0.5: no line) | 0.72 | 0.59 | 0.5 |
| mean error per pixel, of 255 | 5.6 | 1.6 | 0 |

**Going to exact coverage**, if it is ever wanted (the fade centred on the
outline, `clamp(0.5 - d, 0, 1)` from half a pixel inside to half a pixel past,
as Skia, Cairo and NanoVG draw): the rule is one function for the primitives
(`kin_edge_cover` in `kin_sdf_shape.inc.glsl`, whose distance is exact on both
sides) and one line in `shape.frag.glsl`, but the tessellated shapes need their
distance inside the outline too, which they do not carry. The tessellator's
outline vertices would get `outward` vectors as the rim's have (zero today) and
the vertex shader would pull them in by half a pixel along them while the rim
goes half a pixel out, NanoVG's way; the inside's triangles share those
vertices and shrink with them. Strips thinner than a pixel need the pull
clamped so they lose coverage instead of crossing over, and the CPU paths do
the same pull on the CPU. The price is the seams in the table's last rows:
shapes that share an edge each cover part of the pixels on it, as in every
exact renderer, so a per-mesh or per-draw choice would keep both.

A butt or square cap is square to the curve where it ends, not to the last
straight piece the curve was flattened into (`PathContour::start_tangent` and
`end_tangent`): arcs drawn end to end meet without a wedge between them.

### SVG-lite

`kin::read_svg` / `load_svg` read what vector editors export for flat-coloured
artwork into a `Shape`, and `write_svg` / `save_svg` write a Shape any browser
opens:

- elements: `<svg>` (viewBox), `<g>`, `<path>`, `<rect>` (with `rx`, `ry`),
  `<circle>`, `<ellipse>`, `<line>`, `<polyline>`, `<polygon>`, and `<defs>`,
  `<symbol>` and `<use>` for reuse;
- the `transform` attribute, and `fill`, `fill-rule`, `fill-opacity`,
  `stroke`, `stroke-width`, `stroke-linejoin`, `stroke-linecap`,
  `stroke-miterlimit`, `stroke-opacity`, `opacity`, `color`, `display` and
  `visibility`, as attributes or in `style=""`, inherited through groups;
- colours as `#rgb`, `#rgba`, `#rrggbb`, `#rrggbbaa`, `rgb()`, `rgba()`, the
  basic names and `currentColor`.

What is not read (gradients and patterns, text, images, masks, clip paths,
filters, `<style>` sheets, dashes, units other than px) is listed in the
`warnings` argument, and the rest of the file still reads. A group's opacity is
multiplied into its elements' colours rather than composited as a group.

### In the ECS

`kin::ShapeRenderer{.mesh = shared_mesh}` draws a mesh at its entity. Unlike the
sprite renderers it takes the whole world transform, so it turns, scales
unevenly and mirrors (a negative scale) with the entity and its parents. It
sorts (`layer`, `order`, `y_sort`), culls and follows cameras like the other
renderers, and many entities can share one mesh. `RenderQueue::draw_shape`
queues a mesh directly.

Scene files give a shape instead of a mesh: `spec` (`ShapeSpec`) names a box, a
rounded box, an ellipse or a regular polygon `size` big and centred on the
entity, filled and outlined. It can also be `svg`, an SVG-lite file of the
content (`asset`), fitted in `size` or drawn at its own size when `size` is
zero. `Assets2D` makes the mesh (`bind_shape_renderers`) and remakes it when
the spec or the file changes. With `ShapeKind::None` (the C++ default) the mesh
is the game's own. `make_shape(spec, svg)` gives the `Shape` itself.

`games/shapes_demo` is an orrery: planets and moons
turning with their parents, shapes composed in code and a rocket read from
SVG-lite, a zooming and turning camera.

### Cost

Primitives are one 56-byte instance each; triangles draw indexed, 16 bytes a
vertex; both batch across transforms. `kin_draw_bench 200 2000 shapes` draws
2000 tokens a frame, each a filled and stroked circle with a star on it
(RTX 4080 Laptop):

| | CPU to record | GPU |
|---|---|---|
| cached mesh, drawn 2000 times | 0.88 ms | 0.9 ms |
| one merged mesh | 0.83 ms | 0.9 ms |
| drawn as you go (the star tessellated each time) | 5.6 ms | 0.9 ms |

The token is 1 primitive plus 20 vertices and 28 triangles for the star; as
triangles alone it was 140 vertices and 206 triangles, and the cached mesh took
3.5 ms. Tessellating 200 tokens takes 0.54 ms: make meshes once and draw them
many times.

## Text In The World

`kin::TextRenderer` (`kin/ecs/text.hpp`) draws text at an entity: a name over
a head, a sign, a score that floats up. It moves, turns and scales with the
entity and the camera, and sorts by `layer` and `order` among the sprites. Its
font is a font file of the content (`font`, read by `Assets2D` at `size`
points from distance fields where the backend has them, so it stays sharp as
the camera zooms in) or the system's UI font. Lines break at `\n`, and past
`wrap` wide when that is set. `pivot` is the point of the text's box at the
entity, `align` places its lines, and `outline` draws an `outline_color` edge
round each letter.

```cpp
sign.set(kin::TextRenderer{.text = "Shop", .size = 24.0f, .outline = 2.0f});
```

Text is always drawn with the dynamic renderers. Its command's callback puts
the camera back on, since text callbacks draw in screen space. Menus and HUDs
are ui2's.

## Animation

Sprite animation is driven by the general animation system. Sprite frames are
authored as `SpriteTrack` keys inside `Animation` definitions and resolved
through an `AnimationRegistry`.

```cpp
auto fragment = assets.load<kin::AnimationRegistryFragment>("hero.kinanim");

kin::AnimationRegistry animations;
animations.merge(*fragment);

entity.set(kin::AnimationPlayer{
    .registry = &animations,
    .properties = &properties,
    .catalog = &catalog,
});

auto* player = entity.get_mut<kin::AnimationPlayer>();
kin::set_base(*player, "hero.walk");
```

Run animation before rendering:

```text
advance_animation_players(world, dt)
sample_animation_players(world)
animation_events.run(world)
```

Animation assets support `Clip`, `Ref`, `Sequence`, `Parallel`, and `Repeat`
nodes, per-frame pivots, event keys, and per-frame `SpriteBox` hitboxes and
hurtboxes.

```text
animation hero.attack
  clip 0.12
    sprite hero.attack.0 0
    sprite hero.attack.1 0.06 pivot 0.25 0.75
    event 0.06 sound name=sfx value=slash offset 0 -8
```

Raw imported frame rectangles can be expanded into sprite ids and concrete
animations:

```cpp
kin::AnimationImportSet import{
    .texture_id = "actors",
    .texture_path = "actors.png",
    .clips = {{
        .name = "hero.walk",
        .frames = {
            {.source = {0, 0, 16, 16}, .duration = 0.1f},
            {.source = {16, 0, 16, 16}, .duration = 0.1f},
        },
    }},
};

kin::AnimationRegistry animations;
kin::add_animation_sprites(catalog, assets, renderer, import, {.id_prefix = "player"}, &animations);
```

## Animation State Machines

`AnimationStateMachine` maps state names to animation ids and evaluates
bool/float/trigger parameters on each `AnimationPlayer`.

```cpp
auto machine = std::make_shared<kin::AnimationStateMachine>();
machine->initial = "idle";
machine->states["idle"] = "hero.idle";
machine->states["run"] = "hero.run";
machine->transitions.push_back({
    .from = "idle",
    .to = "run",
    .conditions = {{.param = "moving", .op = kin::CondOp::BoolEqual, .bool_value = true}},
    .mode = kin::TransitionMode::ReplaceBase,
});

player.machine = machine;
player.params.set_bool("moving", true);
```

State-machine evaluation runs at the start of `advance_animation_players(...)`.

State machines can be saved as `.kinanimsm` text assets:

```text
statemachine hero
  initial idle
  state idle hero.idle
  state run hero.run
  transition idle -> run when bool:moving == true mode replace
  transition run -> idle when bool:moving == false mode replace
```

## Custom Shaders

A material shader is a fragment shader drawn over a rectangle. Create it once
from precompiled bytecode, then draw it with `draw_shader_surface()`:

```cpp
kin::ShaderDesc desc;
desc.spirv = {bytes.data(), static_cast<kin::u32>(bytes.size())};
desc.num_samplers = 3;        // texture slots the shader declares
desc.num_uniform_buffers = 1; // ShaderParams, when the shader has a uniform block
kin::ShaderHandle shader = renderer.create_shader(desc);

const std::array<kin::Texture, 3> sources{albedo, heights, shadows};
kin::ShaderParams params;
params.uniforms[0] = time;
renderer.draw_shader_surface(rect, shader, params, sources);
```

`sources[i]` binds at fragment sampler slot `i`, up to `kin::MaxShaderSamplers`
(16). In GLSL that is `layout(set = 2, binding = i) uniform sampler2D ...`, and
the uniform block is `layout(set = 3, binding = 0)`. Slots the shader declares
but the draw does not fill are bound to a 1x1 white texture. Overloads taking no
texture, one texture, or two textures are shorthands for the same call.

`create_shader()` reads the SPIR-V itself (`kin::reflect_spirv`, about 10 µs):
the texture, storage buffer and uniform block counts come from the shader, so a
`ShaderDesc`'s may be left alone (one that disagrees is logged, and the
shader's used). Its uniform block can then be set by member name:

```cpp
kin::ShaderParams params = renderer.shader_params(shader); // sized, with the layout
params.set("strength", 0.5f);
params.set("tint", std::array{1.0f, 0.8f, 0.6f, 1.0f});
```

`ShaderParams::uniforms` holds 16 floats by default. Resize it for more, up to
`kin::MaxShaderUniformFloats` (4096, 16 KiB). Declare arrays in the shader as
`vec4`s: std140 pads each element of a `float` array to 16 bytes.

### Editing shaders while the game runs

During development a shader can be loaded from its GLSL source and reloaded
whenever the file is saved, keeping its handle:

```cpp
kin::ShaderFile lava{renderer, "shaders/lava.frag.glsl"};
// each frame:
lava.poll();                                  // recompiled and reloaded when saved
renderer.draw_shader_surface(rect, lava.handle(), params);
```

It compiles with `glslc` (the Vulkan SDK's: the one kin was built with, or
`KIN_GLSLC`), about 0.1 s a save; the reload itself takes ~0.02 ms. An edit
that does not compile is logged (`ShaderFile::error()`) and the last good
shader kept. `kin::compile_glsl()` compiles a file directly, and
`Renderer2D::reload_shader()` replaces any shader in place. Shipped games load
precompiled SPIR-V. Kin embeds its built-in shaders in the engine; game-specific
shader files belong in the game's packaged assets (see [shipping](shipping.md)).

### Shader effects in a scene

A `ShaderEffect` (`kin/ecs/shader_effect.hpp`) draws a fragment shader of the
content over a box at its entity:

```json
"ShaderEffect": {"asset": "shaders/water.frag.glsl", "size": {"x": 400, "y": 100},
                 "params": "speed=3 tint=0.2,0.6,1,1"}
```

- **Where it draws:** the box is centred on the entity (`offset` from it),
  turned and scaled with it. It draws among the world's renderers, by `layer`
  and `order`.
- **Uniforms:** `params` sets the uniform block's members by name. kin sets
  `time` (moved on by `update_shader_effects(world, dt)`) and `size` (the
  box's) itself.
- **Texture:** `texture` names an image of the content, sampled as `sTexture`
  at sampler 0.
- **Loading:** `Assets2D` compiles `.frag.glsl` files with glslc where one is
  found. Without glslc it loads the `.frag.spv` beside the source, which
  Kin Studio writes as the shader is saved. A shipped game needs that `.spv`
  in its content.
- **Hot reload:** a shader that changes is compiled again and reloaded in
  place. A version that does not compile keeps the last good one, and the
  reason is in `Assets2D::problems()`.

Shaders are SPIR-V, so they draw on the Vulkan backend. Elsewhere, and on SDL's
renderer, nothing is drawn and the problem says why.

### Pipelines

The GPU needs a pipeline for each combination of shader, blend mode, target
and vertex layout, and making one costs about 0.5 ms, or up to ~20 ms on a cold
driver cache (first launch, new driver): a hitch on the frame that first draws
it. So:

- `create_shader()` makes the shader's usual pipeline (alpha blend, an RGBA8
  target) at once.
- `Renderer2D::pipeline_record()` lists the pipelines a run made, and
  `prewarm_pipelines(record)` makes them while the next run loads: the engine's
  own at once, a game's as its shader is created (shaders are known across runs
  by their SPIR-V's hash). `run_scene_app` does this for windowed runs, keeping
  the record with the game's saves (`game_data_dir(id) / "pipelines.txt"`, or
  `SceneAppConfig::pipeline_record_path`; an empty path keeps none).

On an RTX 4080 Laptop GPU with a cold driver cache, the first frame drawing a
shader as triangles with `BlendMode::Max` took 10 ms without a record and
0.8 ms with one (the pipeline was made during loading instead).

### Shader geometry

`draw_shader_surface()` covers a rectangle. For a shape that is really a
polygon (a shadow, a hull, a beam), `draw_shader_geometry()` draws triangles
with the same material shader, so the rasterizer decides what is inside and
only the covered pixels run the shader:

```cpp
std::vector<kin::ShaderVertex> vertices;
std::vector<kin::u32> indices;            // three per triangle; empty: vertices are triangles
for (const Shadow& s : shadows) {
    const auto first = static_cast<kin::u32>(vertices.size());
    for (const kin::Vec2f p : s.hull) {
        vertices.push_back({.position = p, .uv = s.uv_of(p), .custom = {s.index, s.height, 0, 0}});
    }
    for (kin::u32 i = 1; i + 1 < s.hull.size(); ++i) {   // a fan over the convex hull
        indices.insert(indices.end(), {first, first + i, first + i + 1});
    }
}
const auto max = renderer.scoped_blend_mode(kin::BlendMode::Max);
renderer.draw_shader_geometry(vertices, indices, shadow_shader, params, sources);
```

- The fragment shader gets `color` and `uv` as for a surface, and each vertex's
  `custom` as `layout(location = 2) in vec4`. One draw can then carry many
  shapes, each with its own parameters, such as an index into a data texture.
- Sources, params and the blend mode work as for `draw_shader_surface()`. With
  `BlendMode::Max`, overlapping shapes combine by the larger, in any order.
- Geometry that isn't whole triangles, or indexes past the vertices, is refused
  and logged; nothing is drawn.
- It needs `capabilities().shader_geometry`: the SDL_GPU backend has it, others
  draw nothing.

### Costly effects at lower resolution

`draw_shader_surface_scaled(resolution, rect, shader, params, ...)` runs the
shader into a pooled render target `resolution` times the size each way, then
stretches it over `rect` with linear filtering. For smooth effects (fog, glow,
soft light) the picture is the same and the cost a fraction: a full-screen
effect at 1280 x 720 took 1.04 ms at full resolution, 0.32 ms at half and
0.16 ms at a quarter, differing by under 0.1/255 a channel on average
(`kin_draw_bench 60 1 scaled`). The shader must work from its UV, not
`gl_FragCoord`.

### Data buffers

Per-object data a shader reads by index can be a storage buffer instead of a
data texture: an array of structs, with no texel format to pack into and no
16,384-row limit.

```glsl
layout(std430, set = 2, binding = 1) readonly buffer Casters { vec4 casters[]; }; // after 1 sampler
```

```cpp
kin::DataBuffer casters = renderer.create_data_buffer(count * sizeof(Caster), data);
renderer.update_data_buffer(casters, 0, count * sizeof(Caster), data);   // or write_data_buffer
renderer.draw_shader_geometry(vertices, indices, shader, params, sources,
                              std::span<const kin::DataBuffer>{&casters, 1});
```

Buffers bind after the shader's textures in set 2 (`kin/renderer/data_buffer.hpp`),
go up with the frame's texture uploads, and need `capabilities().data_buffers`
(SDL_GPU). A draw given fewer buffers than its shader reads is skipped and
logged. Read speed matches a data texture (`kin_draw_bench 80 1 data`: 1000
objects of 64 floats, 64 reads a pixel, about 0.15 ms either way).

### Compute shaders

Work that is the same small sum at every texel (light or fog fields, flow
fields, coverage) can run on the GPU straight into a texture that later draws
sample, instead of being computed on the CPU and uploaded:

```glsl
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, set = 0, binding = 0) readonly buffer Lights { vec4 lights[]; };
layout(set = 1, binding = 0, r32f) uniform writeonly image2D field;
layout(set = 2, binding = 0) uniform Params { vec4 count; };
```

```cpp
kin::ComputeShaderHandle shader = renderer.create_compute_shader(spirv);  // layout read from it
kin::Texture field = renderer.create_storage_texture({512, 512}, kin::TextureFormat::R32Float);
renderer.dispatch_compute(shader, {512, 512}, {.buffers = {&lights, 1}, .outputs = {&field, 1}, .params = &params});
renderer.draw_shader_surface(rect, lighting, {}, std::span<const kin::Texture>{&field, 1});
```

Set 0 holds what the shader reads (sampled `sources`, then read-only
`buffers`), set 1 what it writes (`outputs`, then `output_buffers`), set 2 the
uniform block. The dispatch records in the frame between the draws around it.
`capabilities().compute` (SDL_GPU). A 512 x 512 field of 64 lights took
48.5 ms on the CPU (one core) and under 0.1 ms on the GPU, with 0.08 ms of CPU
to record (`kin_draw_bench 30 1 compute`).

### Data textures

Besides `Rgba8`, textures can hold numbers for shaders to read:

```cpp
std::vector<std::uint16_t> heights(cols * rows);    // one 16-bit value per cell
kin::Texture height_map =
    renderer.create_texture({cols, rows}, kin::TextureFormat::R16Uint, heights.data());
renderer.update_texture(height_map, {x, y}, {1, 1},
                        reinterpret_cast<const kin::u8*>(&new_height));
```

| Format | Bytes per texel | GLSL |
| --- | --- | --- |
| `R16Uint` | 2 | `usampler2D`, `.r` |
| `Rg16Uint` | 4 | `usampler2D`, `.rg` |
| `R32Float` | 4 | `sampler2D`, `.r` |

Read them with `texelFetch(tex, ivec2(x, y), 0)`: they are never filtered.

On SDL_GPU, `create_texture()` and `update_texture()` don't each submit their
own command buffer: a frame's uploads are recorded into one, sent to the GPU
just before the frame (or a read-back), so updates made during a frame apply
to the whole frame. Replacing a whole texture that the frame hasn't drawn yet
cycles its storage, so the upload doesn't wait for earlier frames still reading
it. Texels are copied with streaming stores (the staging memory is uncached),
and with `Renderer2D::set_job_system()` uploads of 1 MB or more are copied on
the workers too. Released textures are kept a few seconds (up to 256 MB) and
reused by `create_texture()` for one of the same size and format, skipping the
driver's create and destroy.

An empty texture (`create_texture()` with no pixels) is cleared on the GPU
rather than sent zeros. Draws send little: a quad is four corners (20 bytes
each) drawn through an index buffer made once, and shaders and textures stay
on the GPU, so a frame's traffic is its geometry and whatever textures change.

Texels made each frame can skip the copy altogether: `write_texture()` hands
its callback the upload memory itself to write them into.

```cpp
renderer.write_texture(shadow_data, {0, 0}, {1024, rows}, [&](std::span<kin::u8> texels) {
    auto* out = reinterpret_cast<float*>(texels.data());
    for (const Caster& c : casters) {   // in order, once: the memory is uncached
        *out++ = c.height;
    }
});
```

The callback must not use the renderer. On other backends it writes a buffer
that is then uploaded as by `update_texture()`. `backend_stats().texture_uploads` and `texture_upload_submits`
count them; `kin_upload_bench [frames] [workers] [big]` measures them.

CPU time per frame on an RTX 4080 Laptop GPU (kin 0.2.3, which submitted each
upload on its own, took about 25 ms for the first row and then stalled 70 ms at
present):

| Uploads a frame | No job system | 3 workers |
| --- | --- | --- |
| 50 created and 50 replaced (256 KB each), 50 half updated | 2.1 ms | 2.1 ms |
| 4 created and 4 replaced (16 MB each), 4 half updated | 11.4 ms | 4.6 ms |
They need `capabilities().data_textures` (the SDL_GPU backend), are only for
shaders (`draw_texture()` refuses them), and every slot that expects one must be
given one, since an empty slot is bound to the white `Rgba8` texture.

Shaders need `capabilities().materials_2d`. The SDL_GPU backend supports all of
the above. The SDL renderer's `gpu` driver draws shader surfaces without source
textures, and other backends draw nothing, so check the capability and provide a
fallback. `engine/shaders/` has working examples.

## Layers

Shapes that must combine before they are laid over the scene (shadows that
darken once where they cross, parts of one piece of art that must not show
through each other) go in a layer:

```cpp
{
    const auto shadows = renderer.begin_layer({.opacity = 0.6f, .resolution = 0.5f});
    for (const Building& b : buildings) {
        draw_shadow(renderer, b);   // same coordinates, clips and viewport as outside
    }
}   // laid over the scene here, once
```

- The layer is a pooled render target. Draws inside use the coordinates they
  would outside, so code moves into a layer unchanged.
- Only the box around what was drawn is laid over (and counted as overdraw),
  not the whole target: sparse layers cost what they cover.
- `resolution` below 1 draws soft content at a fraction of the pixels.
- `blend` sets how the layer is laid over (`Alpha` by default). Layers nest.

In `kin_draw_bench 200 1 layers` (four layers of 30 shadows on a 2560 x 1440
screen), whole-screen targets shaded 15.9 Mpixels a frame, `begin_layer` 2.3,
and at half resolution 1.4. SDL_GPU and SDL's renderer (which keeps no
bounds, so lays over all of its layers); elsewhere the draws go straight to
the current target and the opacity is not applied.

## Clips And Masks

What is drawn can be cut to a rectangle, a path or a mask: anything drawn,
read as how much of each pixel shows. All of them go on one stack, and
`pop_clip()` (or a guard going) pops whichever is on top.

```cpp
{   // a portrait in a round frame, anti-aliased, under the camera like the rest
    auto clip = renderer.scoped_clip(kin::Path::circle(centre, 40.0f));
    renderer.draw_texture(portrait, frame);
}
{   // the level only where a light texture is bright
    auto lit = renderer.scoped_mask([&](kin::Renderer2D& r) { r.draw_texture(light, light_rect); },
                                    {.source = kin::MaskSource::Luminance});
    draw_level(renderer);
}
{   // everything but a sprite's silhouette
    auto cut = renderer.scoped_mask(hero_texture, hero_rect, {.mode = kin::MaskMode::Stencil, .invert = true});
    draw_fog(renderer);
}
```

| Call | Cuts to |
| --- | --- |
| `push_clip(rect)` | a rectangle, untransformed, to whole pixels: the scissor, free |
| `push_clip(path, rule, edge)` | inside a path, under the transform: anti-aliased, or `ClipEdge::Hard` |
| `push_mask(draw, options)` | whatever `draw` draws: shapes, sprites, text, a render target |
| `push_mask(texture, dest, options)` | a texture stretched over `dest` |
| `push_clip(region)` | any of these as a `kin::ClipRegion` value (`to_rect`, `to_path`, `to_mask`, `to_texture`) |

`MaskOptions` says how the mask is read:

- `source`: its `Alpha` (a shape, a silhouette), or its `Luminance` (white
  shows, black hides, as SVG's masks).
- `mode`: `Alpha` multiplies by it (soft edges, fades); `Stencil` shows all or
  nothing, where it reaches `threshold` (cut-outs from a texture's alpha).
- `invert`: show what is outside it instead.
- `resolution`: below 1 for soft masks over soft content, at a fraction of the
  pixels.

Clips and masks nest, each within those open: a pixel shows as far as all of
them let it. Masks drawn inside a layer, a render target or another mask work
as anywhere else.

A hard edge (`ClipEdge::Hard`) keeps each pixel whose centre is inside the
path and drops the rest: no soft edge, but on SDL_GPU no layers either (see
below). Use it for pixel art, and wherever many clips a frame matter more than
smooth corners.

### Queued and in the ECS

A sorted `RenderQueue` reorders commands by their keys, so a clip cannot just
be pushed before some of them and popped after. Clipped content goes in a
group instead: a queue of its own, drawn as one command at the group's key,
through its clip.

```cpp
auto panel = std::make_shared<kin::RenderQueue>(kin::RenderSortMode::LayerThenOrder);
panel->draw_sprite(...);   // sorted among themselves by their own keys
queue.draw_group({.layer = ui_layer, .order = 3}, panel,
                 kin::ClipRegion::to_path(kin::Path::rounded_rect(frame, 12.0f)));
```

The clip is in the queue's coordinates: under the camera, when the queue is
flushed with one. A group whose clip has bounds is culled by them; its content
is culled as it draws. Groups nest.

In the ECS, `kin::ClipGroup` on an entity clips its renderers and every
entity's below it (ChildOf), in its own space, so the clip moves, turns and
scales with it. Its subtree draws as one group at the ClipGroup's layer and
order:

```cpp
window.set(kin::ClipGroup{.clip = kin::ClipRegion::to_path(kin::Path::rounded_rect({-60, -40, 120, 80}, 12)),
                          .order = 10});
```

Groups below groups nest. Clipped renderers are collected with the dynamic
ones (`collect_dynamic_world`), whatever their `static_renderable` says.

Scene files give a ClipGroup's clip as a shape: `shape` (`rect`,
`rounded_rect` or `ellipse`), `size`, `offset` (its centre, from the entity) and
`radius`. Each described field remakes `clip` as it is set (`reshape_clip`).
`ClipShape::None` leaves `clip` to the game.

ui2 widgets clip with `Context::push_clip(bounds, corner_radii)`: the list,
table and tree bodies keep their scrolled rows inside the panel's rounded
corners (only the corners the body touches).

### How they are drawn, and what they cost

A rectangle is the scissor. A path or a mask draws through two pooled layers:
the mask is drawn into one, what it masks into the other, and the second is
laid over through the first, only where the mask was drawn (unless inverted).
A path that is a rectangle and stays one under the transform clips as a
rectangle.

On SDL_GPU (`capabilities().stencil_clips`) hard clips need no layers: the
path's triangles are drawn into the target's stencil buffer, counting at each
pixel how many clips it is inside, and what follows draws only where the count
is full; popping draws them again to count back. Stencil-mode masks (not
inverted) keep their mask layer but read it into the stencil, so what they
mask draws straight on. The stencil buffer, one per target size, is pooled
and attached only to the passes that clip. Elsewhere a hard clip is a
stencil-mode mask of the path, with the same pixels.

In `kin_draw_bench 200 50 masks` (50 cards of 40 quads each on a 1920 x 1080
screen), recording the frame took 0.12 ms unclipped, 0.11 ms with rectangle
clips, 1.15 ms with rounded-rectangle clips (about 20 microseconds of CPU for
each mask, mostly for the render passes its layers begin and end) and 0.31 ms
with hard ones (about 4 microseconds, tessellating each). Prefer rectangles
where they will do and hard edges where they look right; a few dozen smooth
masks a frame are fine.

`capabilities().masks`: SDL_GPU lays masks over in a shader. SDL's renderer
does it by blending for alpha masks (inverted or not, as path clips are),
about 0.08 ms a mask on its GPU drivers; luminance and stencil masks, and its
software renderer, read the layers back and multiply on the CPU, over the
mask's bounds where they are known (paths and textures) and the whole target
otherwise. Elsewhere a path clips to its bounds and a mask lets everything
through, with a warning.

## Cached Targets

A render target whose content changes rarely (a minimap, an icon, a panel, a
static part of the world) can be drawn again only when it does:

```cpp
kin::CachedTarget minimap;
// each frame:
if (minimap.stale(renderer, size, kin::cache_key(camera.x, camera.y, map.version()))) {
    const auto bind = renderer.scoped_render_target(minimap.target());
    renderer.clear(kin::Color::rgba(0, 0, 0, 0));
    draw_minimap(renderer);
}
renderer.draw_texture(minimap.texture(), rect);
```

`stale()` is true the first time, when the size or the key changes, or after
`invalidate()`; `kin::cache_key(...)` hashes plain values into a key.
`reuses()` and `redraws()` count how it went. In `kin_draw_bench 200 1
cached`, a 288 x 288 target of 44 layers cost 4.3 Mpixels and 0.5 ms of CPU a
frame drawn every frame, and 0.08 Mpixels and 0.002 ms cached.

## Mipmaps

A texture drawn much smaller than it is (a big sprite sheet zoomed out, a
high-resolution prerender) shimmers as it moves and reads memory wastefully.
`renderer.set_scale_mode(texture, kin::ScaleMode::Mipmapped)` gives it mipmaps:
smaller copies made on the GPU, sampled trilinearly. Updates remake them. On an
RTX 4080 Laptop GPU, 4000 sprites of a 2048 x 2048 texture drawn at 24 x 24
went from 0.29-0.36 to 0.21-0.23 ms a frame, and a 1-pixel checkerboard drawn
that small from 31 levels off grey to 1 (`kin_draw_bench 1 1 mipmaps`). They
cost a third more texture memory. SDL_GPU, RGBA8 textures that are not render
targets; elsewhere `Mipmapped` is `Linear`.

## Blend Modes

`Renderer2D::set_blend_mode()` (or `scoped_blend_mode()`) sets how later draws
combine with what is under them:

| Mode | Result | For |
|---|---|---|
| `Alpha` | straight alpha over (the default) | most drawing |
| `Additive` | dst + src * src alpha | lights, glows |
| `Multiply` | dst * src | light maps, tinting |
| `Replace` | src | copying |
| `Max` | max(dst, src), each channel and alpha | overlapping shadows, fog of war, coverage, heat maps |
| `Min` | min(dst, src), each channel and alpha | the reverse |

`SpriteRenderer`, `TextureRenderer`, `RectRenderer`, `ShapeRenderer`,
`ShaderEffect` and the particle components have a `blend` field (`alpha`,
`additive`, `multiply`, `max` or `min`). Their queued draws carry
`blend_material(mode)`, which sets that mode for the draw and restores the
previous one afterwards.

`Max` and `Min` let overlapping shapes each be drawn on their own, in any order,
into one target: two shadows that overlap darken it once, not twice. The source
is not weighted by its alpha. The SDL_GPU backend has them; SDL's software
renderer does not (`capabilities().min_max_blend` is false) and draws them as
`Alpha`, logging a warning once.

## Colour

Colours (`kin::Color`) and images hold sRGB values, as image editors and colour
pickers give them. By default kin blends those values as they are (the gamma
pipeline, as most 2D engines do). In a linear pipeline it decodes them to linear
light, blends there, and encodes the result for the display: translucent
overlaps, soft edges, glows, gradients and lights then add up as light does.

```cpp
renderer.set_color_space(kin::ColorSpace::Linear, /*hdr=*/true); // at start-up
renderer.set_color_output({
    .exposure = 1.2f,
    .tonemap = kin::Tonemap::Aces,          // light above white, brought into range
    .lut = night_look,                      // a std::shared_ptr<const kin::ColorLut>
    .dither = true,
});
```

Or in a game's `GameInfo`: `.window = {..., .color_space = kin::ColorSpace::Linear, .hdr = true}`,
set before any scene loads a texture.

![The lighting demo at night, gamma (left) and linear HDR, tonemapped and graded (right)](images/lighting_color.png)

### The linear pipeline

`set_color_space(ColorSpace::Linear, hdr)` (SDL_GPU, `capabilities().linear_color`):

- Colour textures (`create_texture_from_rgba`, loaded images, glyph atlases) are
  made sRGB: the GPU decodes them as it samples, filtering in linear light.
  Data textures (`create_texture`) are never decoded.
- `Color`s given to draws are decoded in the vertex shaders; clear colours on
  the CPU.
- The scene, render targets, layers and post-process passes store linear light:
  8-bit sRGB (`hdr` false), or 16-bit float (`hdr` true), which keeps light
  above white, as from additive glows and bright lights, until the output.
- On the way to the display an output pass applies the exposure and the
  tonemapper and encodes to sRGB.

Set it at start-up. Textures and render targets made before keep the encoding
they were made with (the render target pool is cleared). Post-process shaders
see linear light, so a pass written for sRGB values may need to encode first.

Things that change in linear light:

- A tint that carries a premultiplied opacity (`Color::rgba(o, o, o, o)` over a
  render target) has its colour decoded but not its alpha: give the colour
  channels the opacity encoded, `linear_to_srgb(o)`. Layers do.
- Luminance masks read linear luminance (as SVG's do).
- Light colours and `LightLayer`'s ambient are decoded like any colour: an
  ambient of `(28, 32, 56)` is a darker night than in the gamma pipeline.
  The lighting demo keeps its ambients and adds exposure.
- `read_rgba` returns what the target holds encoded to sRGB (a float one
  clipped at white), before tonemapping and grading; `save_png` of the screen
  returns what is displayed.

`read_rgba` waits for the GPU to draw everything submitted before it: in a
frame, the CPU stops until the GPU has caught up, and the frame is as long as
the two together. `request_read_rgba(region)` submits what is drawn so far and
returns a ticket without waiting; `take_read_rgba(ticket, out, size)` gives the
pixels once the GPU has copied them (true; the ticket is then spent) and false
until then, and with `wait` it waits for them. Taking them a set number of
frames after the request (two or three: by then the GPU has drawn them) keeps a
deterministic run the same whatever the GPU's speed. A backend that cannot read
without waiting reads at the request (SDL_GPU can; the others wait).

SDL's renderer keeps its gamma pipeline: `set_color_space(Linear)` returns
false and changes nothing.

### Output: exposure, tonemapping, grading, dithering

`set_color_output(ColorOutput)` can change every frame (SDL_GPU,
`capabilities().color_output`):

| Field | Does |
| --- | --- |
| `exposure` | scales the light first (linear) |
| `tonemap` | `None` clips at white; `Reinhard` (x / (1 + x)) is gentle; `Aces` is filmic and contrasty |
| `lut`, `lut_to`, `lut_mix`, `lut_strength` | grade the encoded colour through a 3D LUT, cross-faded to a second (day to night) |
| `dither` | adds half an 8-bit step of noise, so dark gradients, fog and vignettes do not band |

Grading works in the gamma pipeline too (exposure and tonemapping do not).

`kin::ColorLut` is a 3D lookup table, 2 to 64 points along each axis, read
trilinearly:

- `ColorLut::load(path)`: a `.cube` file (from Resolve, Photoshop, most
  grading tools), or a PNG strip (size² x size: blue slices left to right) or
  square grid (e.g. 512 x 512 of 8 x 8 tiles).
- `ColorLut::neutral(size).save_png(path)`: a LUT that changes nothing. To make
  a look in any image editor, paste it into a screenshot, grade the whole
  image, and cut the strip out again.
- `ColorLut::apply(color)` grades a colour on the CPU, as the GPU does.

The lighting demo makes a look per time of day from the neutral LUT and
cross-fades between them as the time changes.

A scene can set its own colour output with a `ColorGrade` component
(`kin/ecs/lighting.hpp`). Its fields are `exposure`, `tonemap` (`none`,
`reinhard` or `aces`), `look` (a `.cube` file or a LUT image of the content),
`strength` and `dither`. `EcsScene` sets the colour output each frame while
the component is there, and resets it when the component goes.

`Renderer2D::draw_color_output(picture, source, dest, output, linear)` draws a
picture as the output pass would show it, and `LayerOptions::grade` lays a
layer over that way. An editor uses them to show a graded game in part of its
window.

### Colour maths

`kin/renderer/color.hpp`: `srgb_to_linear`, `linear_to_srgb`, `LinearColor`
(`to_linear`, `to_srgb`), and OKLab (`to_oklab`, `from_oklab`), a space where
equal steps look equal. `mix(a, b, t, ColorMix)` mixes in sRGB values, linear
light, or OKLab: halfway from black to white is 128, 188 or 99, and from red to
green the sRGB middle is a dark olive (128, 128, 0), the OKLab one a bright amber
(208, 168, 0).
`Gradient::mix` picks it for `fill_gradient_rect`; unset, a gradient blends as
the pipeline does.

### Cost

In `kin_draw_bench 200 20000 color` (20,000 translucent quads at 1920 x 1080),
the GPU took 0.67 ms a frame in the gamma pipeline, 0.80 ms linear (the
output pass included), 0.80 ms with an HDR scene, and 0.79 ms HDR tonemapped,
graded through two LUTs and dithered.

## Lighting

`kin::LightLayer` lights a scene after it is drawn: everything in an area is
multiplied by an ambient colour plus the light of each `kin::Light2D`.

![The lighting demo at night: lamps, a campfire, a cyan crystal and a flashlight beam, in linear HDR](images/lighting_demo.png)

```cpp
kin::LightLayer lighting;                         // keep it; it caches a texture

renderer.clear(sky);
draw_world(renderer);
const std::array<kin::Light2D, 2> lights{{
    {.position = lamp, .radius = 150.0f, .color = kin::Color::rgb(255, 200, 120)},
    {.position = fire, .radius = 190.0f, .color = kin::Color::rgb(255, 130, 50),
     .intensity = 1.3f},
}};
lighting.apply(renderer, {0.0f, 0.0f, 960.0f, 540.0f}, night_ambient, lights);
draw_ui(renderer);                                // drawn after: not darkened
```

- A light is brightest at `position` and fades smoothly to nothing at `radius`.
  `intensity` scales it, up to 4.
- Lights add up, and the result can exceed the ambient; a white ambient is
  daylight and leaves the scene as drawn.
- `shape` replaces the round falloff with a texture stretched over the light's
  `2 * radius` square, rotated by `rotation` degrees: its alpha is how much light
  reaches each point. Use it for flashlight cones, spotlights or window light.
- Positions are in the coordinates `apply()` is called in. With a camera, convert
  them to screen positions first.
- `resolution` (default 0.5) is the light map's size relative to the area. Lights
  are smooth, so half resolution is plenty.

**Shadows.** A light with `shadows` is stopped by occluders, passed to
`apply()` as `LightOccluder2D`s: closed outlines, wound clockwise on the screen
(`clockwise(points)` turns one round), what they are made of on the right.

```cpp
const std::array<kin::LightOccluder2D, 1> walls{{{.points = kin::clockwise(wall_corners)}}};
lighting.apply(renderer, area, night_ambient, lights, 0.5f, walls);
```

- What is behind an occluder, seen from the light, gets none of its light. A
  `lit` occluder (the default) is lit itself, only what is behind it is dark;
  otherwise it is dark too.
- `shadow_strength` is how much light the shadows take: 1 all of it, 0.5 half.
- `shadow_softness` is the light's size: its shadows' edges soften, as four
  shadows cast from around it are averaged (four times the cost).
- Each light with shadows is drawn into a target of its own, the shadows
  (`shadow_quads`: the quads behind the edges facing away from it) filled
  black there, and the rest added to the light map. A light that casts no
  shadows costs what it did.

`apply()` needs render targets and blend modes, which the software and GPU
backends both have; it uses no shaders. Where they are missing it returns
`false` and leaves the scene unlit. `games/lighting_demo` has lamps, a campfire, a
coloured crystal and a flashlight, with a day/night cycle.

### Lights in a scene

Scene files and the ECS can do the same with components (`kin/ecs/lighting.hpp`):

```json
{"id": "night", "components": {"SceneLighting": {"ambient": {"r": 30, "g": 32, "b": 60, "a": 255}}}},
{"id": "torch", "parent": "player", "components": {"Transform2D": {},
  "LightComponent": {"color": {"r": 255, "g": 190, "b": 120, "a": 255}, "radius": 160}}}
```

- A world that has a `SceneLighting` is lit. `EcsScene` draws the world, applies
  the light map, and then draws what is on the UI layer and above, which stays
  unlit.
- A `LightComponent` lights from where its entity is. It turns with its entity,
  and its radius scales with the entity's scale.
- `shape` names an image of the content that shapes the light.
- `shadows` on a `LightComponent` (with `shadow_strength` and
  `shadow_softness`, the latter scaled with its entity) makes `LightOccluder`s
  stop it. An occluder is a box (`size`), a circle (`radius`) or a polygon
  (`points`), turned and scaled with its entity and moved by `offset`; or, on
  an entity with a `TilemapComponent`, `tiles`: the map's solid cells (those
  of `layer`; empty: every layer that collides), joined into outlines.
  `scene_occluders(world, to_screen)` returns them as `LightOccluder2D`s
  (`occluder_outlines(entity, to_screen)`, one entity's, for editors).
- `scene_lights(world, to_screen)` returns a world's lights as `Light2D`s, placed
  through a camera's view transform.
- `apply_scene_lighting(renderer, layer, world, to_screen, area)` lights the
  world the way `EcsScene` does, for code that draws its own world.
- The first `SceneLighting` found is the scene's. Turning it off
  (`enabled: false`) leaves the scene unlit.
- `EcsSceneRenderConfig::scene_lighting = false` turns off both the lighting and
  the colour grade.

## Performance And Data Layout Notes

Rendering should keep hot per-frame components small and push editor/debug
metadata into catalogs, assets, or cold companion components.

Current hot render components:

- `Transform2D`
- `SpriteRenderer`
- `TextureRenderer`
- `RectRenderer`
- `LineRenderer`

Prefer `SpriteRef` ids over concrete `Sprite`/`Texture` data on entity
components. Keep catalogs, animation registries, and loaded asset handles in
scene-owned resources.

### Sprite batches

`Renderer2D::draw_sprites(texture, sprites)` draws many quads from one texture
in order: each `SpriteInstance` (dest, source, tint, rotation, pivot, flip) draws
what `draw_texture()` would. The SDL_GPU backend submits them as one instanced
draw (a 52-byte instance per quad, expanded by `sprite_instanced.vert`); other
backends draw them one by one. `RenderQueue` flushes hand every run of
consecutive same-texture sprite commands to it, so ECS sprites batch without
changes, as long as neighbours in draw order share a texture. Y-sorted sprites
of several kinds interleave, so put them in one atlas (a `SpriteCatalog` sheet,
or `TextureRenderer::source` regions of one texture): a texture change ends the
run and starts a new draw.

`RenderQueue` stores plain sprites (a valid texture, no material, not in output
pixels) compactly: the quad, its key and a texture index, about half a
`RenderCommand`, with one texture reference per distinct texture instead of one
per sprite. `flush()` sorts and draws them without ever building commands;
`commands()`, `sort_commands()` and the presorted flushes convert them, in
submission order, the first time they are asked for, so readers of the queue see
ordinary Texture and Sprite commands. `cull(view, first, last)` counts
submissions (`submitted()`), not positions.

Both ends can use worker threads for large workloads, with the same result as
a single thread: `SpriteRenderOptions::jobs` has `collect_static()` and
`collect_dynamic()` prepare `TextureRenderer` tables of 8,192 or more entities in
chunks: workers count each chunk's sprites, the queue reserves room for all of
them (`RenderQueue::reserve_sprites()`), and workers write each into its slot
(`write_sprite()`), in row order; and after
`Renderer2D::set_job_system(jobs)` the SDL_GPU backend fills `draw_sprites()`
batches of 16,384 or more in parallel.

## Fixed-Timestep Render Interpolation

`SceneContext::alpha` carries the fixed-timestep interpolation factor into
render contexts: the fraction of the next sim step elapsed at render time
(`accumulator / fixed_dt`, in `[0, 1)`). It defaults to `1.0` so contexts that
do not interpolate render the latest stepped state, and is `0.0` in update
contexts and headless fixed-frame renders.

To render smooth motion at sim rates below the display rate (e.g. a 30Hz sim
on a 60Hz display), store the previous stepped value and lerp during render:

- capture `prev_pos = pos` at the start of each sim step (before any system
  moves the entity);
- in render-phase sync, position visuals at `lerp(prev_pos, pos, ctx.alpha)`;
- interpolate the camera the same way, or panning will stutter even when
  entities are smooth.

The pattern: a `ParallelEligible`
native captures `prev_pos` each step, `begin_interpolated_view(ctx.alpha)`
lerps the camera, and all `world_to_screen` consumers pick the interpolated
view up automatically. Death/teleport visuals must force one final sync so the
last pose is not interpolated from a stale previous position.

### Frame pacing

A display's frame times jitter around the step: at 60 steps a second, 16.5 ms
then 16.9 ms. Counted as measured, the accumulator crosses a step boundary early
or late, and some frames run 0 updates and the next 2, which shows as judder in
whatever `update()` moves. `App::run` therefore counts a frame time within
`AppConfig::snap_tolerance` (1 ms by default; `WindowedAppConfig` has it too) of
a whole number of steps as exactly that many (`kin::FrameTimeSnapper`).

- The time snapped away is kept and paid back a whole step at a time, so game
  time keeps up with real time: a 59.94 Hz display drops one step every 17 s.
- Frame times not near a whole number of steps (hitches, unpaced frames shorter
  than a step) are counted as measured.
- `AppFrameStats::snapped_frame_time` is what the accumulator was given.
- Set `snap_tolerance` to 0 to count every frame as measured.
