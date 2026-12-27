"""Spatial and temporal evidence from RenderProbe, draw order and 3D submissions."""
from collections import defaultdict
from itertools import combinations
import math

from audit_ui import area, intersect


def sub(a, b):
    return [x-y for x, y in zip(a, b)]


def dot(a, b):
    return sum(x*y for x, y in zip(a, b))


def world(vertex, m):
    x, y, z = vertex
    return tuple(m[i]*x + m[i+4]*y + m[i+8]*z + m[i+12] for i in range(3))


def plane(triangle):
    a, b, c = triangle
    x, y, z = sub(b, a)
    u, v, w = sub(c, a)
    normal = [y*w-z*v, z*u-x*w, x*v-y*u]
    length = math.hypot(*normal)
    if length <= 1e-12:
        return None
    axis = max(range(3), key=lambda i: abs(normal[i]))
    unit = [n / math.copysign(length, normal[axis]) for n in normal]
    return axis, unit, dot(unit, a)


def overlap(a, b, axis):
    # Separating axes on the dominant plane. Shared vertices and edges are harmless.
    i, j = (axis+1) % 3, (axis+2) % 3
    for tri in (a, b):
        for p, q in zip(tri, tri[1:]+tri[:1]):
            x, y = p[j]-q[j], q[i]-p[i]
            first = [x*t[i]+y*t[j] for t in a]
            second = [x*t[i]+y*t[j] for t in b]
            span = min(max(first)-min(first), max(second)-min(second))
            if min(max(first), max(second)) - max(min(first), min(second)) <= max(1e-6*math.hypot(x, y), .001*span):
                return False
    return True


def geometry(copies, meshes, emit, limits):
    planes = defaultdict(list)
    checked = pairs = 0
    matched = set()
    for name, obj in copies:
        if not obj["opaque"] or obj["mesh"] not in meshes:
            continue
        for index, local in enumerate(meshes[obj["mesh"]]):
            checked += 1
            if checked > 48000 or pairs > 150000:
                limits.add("Triangle or candidate pair limit reached")
                return
            tri = [world(p, obj["matrix"]) for p in local]
            surface = plane(tri)
            if not surface:
                emit("scene.degenerate", f'mesh-{obj["mesh"]}', obj["frame"],
                     f'Zero-area triangle {index} on {name}', rect=obj.get("rect"), severity="observation")
                continue
            axis, normal, distance = surface
            group = tuple(round(n, 4) for n in normal)
            bucket = math.floor(distance / .0001)
            for cell in (bucket-1, bucket, bucket+1):
                for other, old, points, previous in planes[group, cell]:
                    pairs += 1
                    if pairs > 150000:
                        limits.add("Triangle candidate pair limit reached")
                        return
                    key = (other, name)
                    if key in matched or any(abs(dot(normal, p)-distance) > .0001 for p in points):
                        continue
                    if not overlap(points, tri, axis):
                        continue
                    matched.add(key)
                    rect = intersect(old["rect"], obj["rect"]) if "rect" in old and "rect" in obj else None
                    emit("scene.coplanar", name if other == name else f"{other} + {name}", obj["frame"],
                         f'Opaque triangles {previous} and {index} overlap within 0.0001 world units',
                         rect=rect, severity="observation")
            planes[group, bucket].append((name, obj, tri, index))


def oscillates(history, key):
    return (len(history) == 3 and history[0]["frame"]+2 == history[1]["frame"]+1 == history[2]["frame"]
            and history[0][key] == history[2][key] != history[1][key])


def order(records, emit, code):
    previous = {}
    for frame, entries in sorted(records.items()):
        for one, two in combinations(sorted(entries)[:128], 2):
            a, b = entries[one], entries[two]
            rect = intersect(a["rect"], b["rect"])
            if area(rect) <= 1:
                continue
            pair = one, two
            history = previous.get(pair, [])[-2:] + [dict(frame=frame, order=a["depth"] < b["depth"])]
            if oscillates(history, "order"):
                emit(code, f"{one} + {two}", frame-1, "Overlapping draws reverse order and switch back", rect=rect)
            previous[pair] = history


def analyze(rows, probe, emit, limits, checks):
    size = probe["width"], probe["height"]
    events = probe["events"]
    if "render" in checks:
        for event in events:
            r = event["rect"]
            label = ", ".join(str(c.get("name") or c.get("scope") or c.get("source") or c.get("entity"))
                              for c in event.get("culprits", [])[:3])
            emit("render." + event["kind"], label or f'tile {r["x"]},{r["y"]}', event["peak_frame"],
                 f'{event["frames"]} affected frames, peak delta {event["peak_delta"]:g}',
                 rect=[r[k] for k in "xywh"], score=event["peak_delta"],
                 severity="warning" if event["kind"] == "flicker" else "observation")
        draws = defaultdict(dict)
        for row in rows:
            if row["kind"] == "draw":
                frame = draws[row["frame"]]
                frame.setdefault(f'{row["name"]}#{row["source"]}', dict(depth=len(frame), rect=row["rect"]))
        order(draws, emit, "render.draw_order")
    if "scene" not in checks:
        return
    meshes, views, history, near = {}, {}, {}, {}
    objects = defaultdict(list)
    alpha = defaultdict(lambda: defaultdict(dict))
    for row in rows:
        kind, frame = row["kind"], row["frame"]
        if kind == "mesh":
            meshes[row["id"]] = row["triangles"]
            if len(row["triangles"]) < row["total"]:
                limits.add("Mesh export limited to 24000 triangles")
        elif kind == "limited":
            limits.add(row["detail"])
        elif kind == "view" and frame:
            view = row["view"]
            views[frame, view] = row
            name = f"view-{view}"
            for note in row["fallbacks"]:
                emit("scene.fallback", name + "/" + note.split(":")[0], frame, note)
            h = history[view] = history.get(view, [])[-2:] + [row]
            for field, code in (("lod", "lod_oscillation"), ("instances", "visibility_pop"),
                                ("shadows", "shadow_instability"), ("eye", "camera_jitter")):
                if oscillates(h, field):
                    correlated = any(e["first_frame"] <= frame-1 <= e["last_frame"] for e in events)
                    emit("scene." + code, name, frame-1, f'{field} alternated from {h[0][field]} to {h[1][field]}',
                         severity="warning" if correlated else "observation")
            if len(h) > 1 and "exposure" in row and "exposure" in h[-2]:
                a, b = h[-2]["exposure"], row["exposure"]
                if min(a, b) <= 0 or max(a, b) > min(a, b)*2:
                    emit("scene.exposure", name, frame, f'Exposure changed from {a:g} to {b:g}')
        elif kind == "object" and frame:
            view = row["view"]
            camera = views[frame, view]
            key = row["history"] or row["id"] or f'mesh-{row["mesh"]}-{row["index"]}'
            name = f"view-{view}/{key}"
            if row["id"] or row["history"]:
                h = near[name] = near.get(name, [])[-2:] + [
                    dict(frame=frame, clipped=0 < row["depth"] <= camera["near"])]
                if oscillates(h, "clipped"):
                    emit("scene.near_clip", name, frame-1, "Object center alternates across the camera near plane",
                         severity="observation")
            if "rect" in row:
                factors = size[0]/camera["width"], size[1]/camera["height"]
                row = dict(row, rect=[v*factors[i % 2] for i, v in enumerate(row["rect"])])
            if not all(0 <= row[k] <= 1 for k in ("metallic", "roughness")):
                emit("scene.material", name, frame, "Metallic or roughness outside [0,1]", rect=row.get("rect"))
            if row["alpha"] and "rect" in row:
                alpha[view][frame][name] = row
            objects[view, frame].append((name, row))
    if not views:
        raise ValueError("No 3D view observed. Use a probe-enabled 3D player and GPU backend")
    for view in history:
        order(alpha[view], emit, "scene.transparent_order")
        first = next(frame for frame, n in views if n == view)
        geometry(objects[view, first], meshes, emit, limits)
        if all(not r["triangles"] and not r["instances"] for (f, v), r in views.items() if v == view):
            emit("scene.empty_view", f"view-{view}", first, "No CPU-visible geometry in any sampled frame")
    for view, frame in views:
        copies = objects.get((view, frame), [])
        if (view, frame-1) not in views or (view, frame+1) not in views:
            continue
        absent = {name for name, _ in objects.get((view, frame-1), [])} & {
            name for name, _ in objects.get((view, frame+1), [])}
        for name in absent.difference(n for n, _ in copies):
            if "/mesh-" not in name:
                emit("scene.missing_object", name, frame, "Stable object disappeared for one submission")


def picks(rows, rect, emit, limits):
    sample = []
    for r in rows:
        if r["kind"] != "pick":
            continue
        if not r["available"]:
            limits.add("Pick buffer unavailable")
            continue
        sample = sample[-2:] + [r]
        if oscillates(sample, "id") and all(p["id"] for p in sample):
            depths = [p["depth"] for p in sample]
            if max(depths)-min(depths) <= max(.0001, .0001*abs(depths[0])):
                emit("scene.depth_conflict", f'{sample[0]["id"]} + {sample[1]["id"]}', sample[1]["frame"],
                     "Pixel owner alternated at nearly equal camera depths", rect=rect)
    if not sample or not any(p["id"] for p in sample):
        limits.add("No usable pick IDs at the sampled pixel")


def temporal(work, final, emit, limits):
    """Look for residual edges in the last four captures, at bounded analysis resolution."""
    try:
        import numpy as np
        from PIL import Image
    except ImportError:
        limits.add("Install Pillow and NumPy for pixel trail and luminance checks")
        return
    history = []
    for frame in range(final-3, final+1):
        with Image.open(work / f"frame-{frame}.png") as image:
            w, h = image.size
            image.thumbnail((960, 540))
            history.append(np.asarray(image.convert("L"), dtype=np.float32))
    a, b, c, d = history
    if all(np.mean((x < 3) | (x > 252)) > .995 for x in history):
        emit("render.clipped_range", "screen", final, "Almost every pixel is black or white in four frames")
    # A strong leading change followed by a smaller, decaying change on the same pixels.
    # Animated fades can look similar. Keep these observations separate from confirmed faults.
    first, second, third = b-a, c-b, d-c
    trail = ((abs(first) > 40) & (first*second > 0) & (second*third > 0) &
             (abs(second) < .75*abs(first)) & (abs(third) < .9*abs(second)) & (abs(third) >= 3))
    shimmer = ((abs(first) > 8) & (first*second < 0) & (second*third < 0) &
               (abs(a-c) <= 3) & (abs(b-d) <= 3))
    for mask, code, text in ((trail, "trail", "Fading pixel trail, possible ghosting"),
                             (shimmer, "shimmer", "Luminance alternates at fixed pixels")):
        ys, xs = np.nonzero(mask)
        if len(ys) >= max(12, mask.size*.0001):
            sx, sy = w / mask.shape[1], h / mask.shape[0]
            rect = [float(xs.min()*sx), float(ys.min()*sy), float((xs.max()-xs.min()+1)*sx),
                    float((ys.max()-ys.min()+1)*sy)]
            emit("render." + code, "screen", final-1, text, rect=rect, severity="observation", score=len(ys))
