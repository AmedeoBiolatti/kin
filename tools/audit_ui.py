"""Check solved UI2 layout and interactions in logical window coordinates."""
from collections import defaultdict
from itertools import combinations
import math


def intersect(a, b):
    x, y = max(a[0], b[0]), max(a[1], b[1])
    return [x, y, max(0, min(a[0]+a[2], b[0]+b[2])-x), max(0, min(a[1]+a[3], b[1]+b[3])-y)]


def area(rect):
    return max(0, rect[2]) * max(0, rect[3])


def check_contrast(folder, findings, limits):
    # UI2 estimates the background from the last solid fill. The fill might
    # be elsewhere, or a later panel might have covered the text. Require
    # low local contrast in the final pixels too when we have a capture.
    groups = defaultdict(list)
    for key, row in findings.items():
        if row["code"] == "ui.low_contrast" and row.get("image") and row["rect"]:
            groups[row["image"]].append((key, row))
    if not groups:
        return
    try:
        from PIL import Image
    except ImportError:
        limits.add("Install Pillow to check UI contrast estimates against the captured pixels")
        return
    linear = [v/12.92 if v <= .04045 else ((v+.055)/1.055)**2.4 for v in (i/255 for i in range(256))]
    for path, group in groups.items():
        with Image.open(folder / path) as image:
            pixels = image.convert("RGB").load()
            for key, row in group:
                x, y, w, h = intersect(row["rect"], [0, 0, *image.size])
                if w*h < 16:
                    continue
                step = max(1, math.ceil(math.sqrt(w*h / 8192)))
                luminance = []
                for j in range(math.floor(y), math.ceil(y+h), step):
                    for i in range(math.floor(x), math.ceil(x+w), step):
                        r, g, b = pixels[i, j]
                        luminance.append(.2126*linear[r] + .7152*linear[g] + .0722*linear[b])
                luminance.sort()
                trim = len(luminance)//50
                ratio = (luminance[-trim-1]+.05) / (luminance[trim]+.05)
                if ratio >= 4.5:
                    del findings[key]
                else:
                    row["score"] = 4.5-ratio
                    row["detail"] = f'Captured contrast {ratio:.2f} to 1. UI2 estimated {row["detail"]}'


def check_layout(nodes, viewport, names, report):
    siblings = defaultdict(list)
    for index, node in enumerate(nodes):
        r = node["rect"]
        if not area(r):
            continue
        target = names.get(node["owner"]) or f'layout-{node["context"]}/{node["owner"] or index}'
        parent = nodes[node["parent"]] if 0 <= node["parent"] < index else None
        if not parent or node["floating"]:
            if viewport and area(intersect(viewport, r)) < area(r) - 1:
                report("offscreen", target, "Root or floating panel leaves the viewport", rect=r, parent=viewport)
            continue
        if node["overlay"]:
            continue
        x, y, w, h = parent["rect"]
        l, t, right, bottom = parent["padding"]
        content = [x+l, y+t, max(0, w-l-right), max(0, h-t-bottom)]
        for axis, scroll in enumerate(("scroll_x", "scroll_y")):
            if parent[scroll]:
                continue
            low = content[axis] - r[axis]
            high = r[axis]+r[axis+2] - content[axis]-content[axis+2]
            excess = max(low, high)
            if excess > 1:
                side = ("left", "top")[axis] if low > high else ("right", "bottom")[axis]
                report("child_overflow", target, f'Child extends {excess:g} px beyond parent {side} padding',
                       rect=r, parent=content, score=excess, severity="error")
        # A scrollport can deliberately hide descendants several levels down.
        ancestor = parent
        while not (ancestor["scroll_x"] or ancestor["scroll_y"]):
            if ancestor["parent"] < 0:
                if area(intersect(r, node["visible"])) < .98 * area(r):
                    report("clipped", target, "An ancestor clips this child", rect=r, parent=node["visible"])
                break
            ancestor = nodes[ancestor["parent"]]
        siblings[node["parent"], node["layer"]].append((target, r))
    for group in siblings.values():
        for (one, a), (two, b) in combinations(group[:256], 2):
            overlap = intersect(a, b)
            if min(overlap[2:]) > 1 and area(overlap) > .05 * min(area(a), area(b)):
                report("sibling_overlap", f"{one} + {two}", "Siblings overlap on the same layer",
                       rect=overlap, parent=a, score=area(overlap))


def check_controls(rows, meta, names, report):
    tab = set(meta["tab"])
    hits = {r["id"]: (i, r) for i, r in enumerate(rows) if r["kind"] == "hit"}
    enabled = {r["id"]: r for r in rows if r["kind"] == "control" and r["enabled"] and not r["blocked"]}
    focus = None
    for key, control in enabled.items():
        name, bounds = names[key], control["rect"]
        if control["focused"]:
            focus = name
        if not control["focusable"]:
            continue
        if not control["visible"] or not area(bounds) or not area(intersect(bounds, meta["viewport"])):
            if control["focused"] or key in hits:
                report("hidden_control", name, "Invisible or offscreen control accepts input", rect=bounds)
            continue
        if key not in tab and not meta["trap"]:
            report("unreachable", name, "Focusable control absent from keyboard traversal", rect=bounds)
        if key not in hits:
            continue
        order, hit = hits[key]
        live = intersect(hit["rect"], hit.get("clip", meta["viewport"]))
        if area(intersect(bounds, live)) < .8 * area(bounds):
            report("hit_mismatch", name, "Hit region covers less than 80% of the control", rect=bounds, parent=live)
        for other, (i, higher) in hits.items():
            if (other not in enabled or other == key or enabled[other]["parent"] == key or
                    control["parent"] == other or (higher["z"], i) <= (hit["z"], order)):
                continue
            cover = intersect(higher["rect"], higher.get("clip", meta["viewport"]))
            if area(live) and area(intersect(live, cover)) >= .99 * area(live):
                report("covered", name, f'{names[other]} covers the hit region', rect=live, parent=cover)
                break
    if meta["trap"] and not tab:
        report("focus_trap", str(meta["trap"]), "Active focus trap has no traversal targets")
    return focus, len(tab)


def analyze(rows, emit, size, route=None):
    groups = defaultdict(list)
    for row in rows:
        if "context" in row:
            groups[row["frame"], row["context"]].append(row)
    if not groups:
        raise ValueError("No UI2 layout or controls observed")
    history = {}
    traversal = defaultdict(list)
    for (frame, context), records in groups.items():
        meta = next((r for r in records if r["kind"] == "ui"), None)
        viewport = meta and meta["viewport"]
        names = {r["id"]: r["key"] or f'{r["role"]}-{r["id"]}' for r in records if r["kind"] == "control"}

        def pixels(rect):
            if not rect or not viewport or not area(viewport):
                return rect
            return [(v - (viewport[i] if i < 2 else 0)) * size[i % 2] / viewport[2+i % 2]
                    for i, v in enumerate(rect)]

        def report(code, name, message, rect=None, parent=None, **options):
            emit("ui." + code, name, frame, message, rect=pixels(rect), parent=pixels(parent), **options)

        layouts = []
        for r in records:
            if r["kind"] == "layout":
                if r["index"] == 0:
                    layouts.append([])
                if not layouts or r["index"] != len(layouts[-1]) or r["parent"] >= r["index"]:
                    raise ValueError("Invalid UI layout trace")
                layouts[-1].append(r)
            elif r["kind"] == "diagnostic":
                severity = "error" if r["code"] in ("text_overflow", "duplicate_id", "unbalanced_stack",
                                                     "invalid_rect") else "warning"
                target = r["widget"] or f'{context}@{r["rect"][0]:.0f},{r["rect"][1]:.0f}'
                report(r["code"], target, r["detail"], rect=r["rect"], severity=severity)
            elif r["kind"] == "control":
                name = names[r["id"]]
                key = context, r["id"]
                previous = history.get(key, [])
                if len(previous) == 2 and previous[0][0] == frame-2 and previous[1][0] == frame-1:
                    if previous[0][1] == r["rect"] and max(abs(a-b) for a, b in zip(previous[1][1], r["rect"])) >= 1:
                        report("layout_jitter", name, "Control bounds alternate between frames",
                               rect=r["rect"], parent=previous[1][1])
                history[key] = previous[-1:] + [(frame, r["rect"])]
        for nodes in layouts:
            check_layout(nodes, viewport, names, report)
        if meta:
            focus, count = check_controls(records, meta, names, report)
            if route == "tab" and frame % 2 == 0 and count > 1:
                traversal[context].append(focus)
                if len(traversal[context]) >= 3 and len(set(traversal[context][-3:])) == 1:
                    report("focus_stuck", focus or str(context), "Three Tab presses left focus unchanged")
