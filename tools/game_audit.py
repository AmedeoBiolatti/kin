"""Reference-free QA passes. Each variant and each evidence replay gets a fresh player."""
import json
from itertools import product
import math
import struct
import tempfile

import audit_scene
import audit_ui
from automation.kintest import runner
from eval.kineval import common
from report_game_assets import fields

LEVELS = ("observation", "warning", "error")
AXES = ("resolutions", "locales", "ui_scales", "graphics", "cameras", "inputs")
ROUTES = {"idle": 1, "tab": 6, "dialog": 6, "controller": 12, "scroll": 4}


def nonempty(value):
    return isinstance(value, str) and value.strip()


def validate(spec, frames, args):
    fields(spec, ("checks", "signals", "suppress", "fail_on", *AXES), "game audit")
    for key in ("checks", "suppress", "signals", *AXES):
        if key in spec and (not isinstance(spec[key], list) or not spec[key]):
            raise ValueError(f"audit.{key} needs a nonempty list")
    checks = spec.get("checks", [])
    if not checks or set(checks) - {"ui", "render", "scene", "simulation"} or len(set(checks)) != len(checks):
        raise ValueError("Choose distinct ui, render, scene or simulation checks")
    if ("simulation" in checks) != ("signals" in spec) or ("cameras" in spec and "scene" not in checks):
        raise ValueError("Simulation requires signals and cameras require scene checks")
    if spec.get("fail_on", "error") not in LEVELS:
        raise ValueError("Unknown audit failure level")
    if math.prod(len(spec.get(key, [None])) for key in AXES) > 64:
        raise ValueError("Split audit matrices larger than 64 variants")
    for key in AXES:
        if key in spec and len(set(map(str, spec[key]))) != len(spec[key]):
            raise ValueError(f"Duplicate audit.{key} variant")
    for key, flags in (("graphics", ["--graphics"]), ("locales", ["--locale", "--pseudo-locale"]),
                       ("ui_scales", ["--ui-scale"]), ("resolutions", ["--width", "--height"])):
        if key in spec and any(a.split("=")[0] in flags for a in args):
            raise ValueError(f"Use audit.{key} without duplicate game arguments")
    for size in spec.get("resolutions", []):
        if (not isinstance(size, list) or len(size) != 2 or
                any(type(n) is not int or not 1 <= n <= 8192 for n in size)):
            raise ValueError("Expected audit resolution [width, height] up to 8192")
    for scale in spec.get("ui_scales", []):
        common.number(scale, "ui_scale", .5, 4)
    for locale in spec.get("locales", []):
        common.identifier(locale)
    for key, options in (("graphics", ("low", "medium", "high", "auto")),
                         ("cameras", ("stationary", "orbit", "slow_pan", "approach", "retreat"))):
        if any(v not in options for v in spec.get(key, [])):
            raise ValueError(f"Unknown audit.{key} value")
    for route in spec.get("inputs", []):
        if route not in ROUTES or frames < ROUTES[route]:
            raise ValueError("Unknown input route or insufficient frames for route")
    for row in spec.get("suppress", []):
        fields(row, ("code", "target", "reason"), "audit suppression")
        if not all(nonempty(row.get(k)) for k in ("code", "target", "reason")):
            raise ValueError("Audit suppressions need an exact code, target and reason")
    for signal in spec.get("signals", []):
        fields(signal, ("name", "path", "when", "rule", "limit", "window", "severity"), "audit signal")
        common.identifier(signal["name"])
        for path in (signal["path"], signal.get("when", "/")):
            if not isinstance(path, str) or not path.startswith("/"):
                raise ValueError("Signal paths must be JSON pointers into scene state")
        rule = signal["rule"]
        if rule not in ("min", "max", "delta", "jitter", "stalled", "growth", "required", "forbidden"):
            raise ValueError("Unknown signal rule")
        if rule not in ("required", "forbidden"):
            common.number(signal["limit"], "signal limit", None if rule in ("min", "max") else 0)
        elif "limit" in signal:
            raise ValueError("Boolean rules have no limit")
        if signal.get("severity", "error") not in LEVELS:
            raise ValueError("Unknown signal severity")
        if rule in ("stalled", "growth"):
            common.number(signal["window"], "signal window", 1, frames-1, integer=True)
        elif "window" in signal or frames < {"delta": 2, "jitter": 3}.get(rule, 1):
            raise ValueError("Unexpected window or insufficient frames for signal")
    return spec


def variants(spec):
    for axes in product(*(spec.get(k, [None]) for k in AXES)):
        size, locale, scale, graphics, camera, route = axes
        args = []
        env = {"KIN_AUDIT_TRACE": ",".join(spec["checks"])}
        if size:
            env["KIN_AUDIT_SIZE"] = f"{size[0]}x{size[1]}"
        if locale:
            args.append("--pseudo-locale" if locale == "pseudo" else "--locale=" + locale)
        if scale:
            args += ["--ui-scale", str(scale)]
        if graphics:
            args.append("--graphics=" + graphics)
        if camera:
            env["KIN_AUDIT_CAMERA"] = camera
        if route and route != "idle":
            env["KIN_AUDIT_INPUT"] = route
        yield args, env, {key: v for key, v in zip(AXES, axes) if v is not None}


def signals(frames, spec, emit, limits):
    for signal in spec.get("signals", []):
        name, rule = signal["name"], signal["rule"]
        window = signal.get("window", 2 if rule == "jitter" else int(rule == "delta"))
        history = []
        measured = False
        for row in frames:
            state = row["state"]
            if "when" in signal:
                enabled = runner.pointer(state, signal["when"])
                if type(enabled) is not bool:
                    raise ValueError(f"{name} requires boolean {signal['when']}")
                if not enabled:
                    history.clear()
                    continue
            value = runner.pointer(state, signal["path"])
            if value is runner.MISSING:
                raise ValueError(f"Missing signal {name} at frame {row['frame']}")
            score = 1
            if rule in ("required", "forbidden"):
                if type(value) is not bool:
                    raise ValueError(f"Expected boolean {name}")
                failed = value != (rule == "required")
                detail = f"{rule} condition was {value}"
            else:
                vector = value if isinstance(value, list) else [value]
                if not vector or (rule in ("min", "max", "growth") and len(vector) != 1):
                    raise ValueError(f"Unexpected dimensions for {name}")
                vector = tuple(common.number(x, name) for x in vector)
                if history and len(vector) != len(history[0]):
                    raise ValueError(f"Changing dimensions for {name}")
                history.append(vector)
                if len(history) <= window:
                    continue
                history = history[-(window+1):]
                limit = signal["limit"]
                observed = vector[0]
                if rule == "growth":
                    observed -= history[0][0]
                elif rule == "stalled":
                    observed = max(math.dist(v, history[0]) for v in history)
                elif rule == "delta":
                    observed = math.dist(vector, history[0])
                elif rule == "jitter":
                    observed = math.dist(history[1], vector) if math.dist(history[0], vector) <= limit*.1 else 0
                failed = observed <= limit if rule == "stalled" else observed < limit if rule == "min" else observed > limit
                score = abs(observed-limit)
                detail = f"{rule} measured {observed:g}, limit {limit:g}"
            measured = True
            if failed:
                emit("simulation." + name, signal["path"], row["frame"], detail, score=score,
                     severity=signal.get("severity", "error"))
        if not measured:
            limits.add(f"{name} had no active sample window")


def trace(work, count):
    path = work / "audit.jsonl"
    if not path.is_file() or not (work / "probe.json").is_file():
        raise ValueError("No audit trace. Enable KIN_ENABLE_RENDER_PROBE in the QA build")
    with path.open(encoding="utf-8") as src:
        rows = [json.loads(line, object_pairs_hook=common.unique_object) for line in src]
    frames = [r for r in rows if r["kind"] == "frame"]
    probe = common.read_json(work / "probe.json")
    if (probe.get("schema") != "kin.render_probe/1" or probe.get("frames") != count
            or [r["frame"] for r in frames] != list(range(1, count+1))):
        raise ValueError("Incomplete render or audit trace")
    return rows, frames, probe


def runtime_diagnostics(work, emit):
    log = work / "player.log"
    if not log.is_file():
        return
    with log.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            try:
                entry = json.loads(line)
            except json.JSONDecodeError:
                continue
            if (not isinstance(entry, dict) or entry.get("schema") != "kin.log/1" or
                    entry.get("level") not in ("WARN", "WARNING", "ERROR", "FATAL")):
                continue
            category, message = entry["category"], entry["message"]
            if category not in ("asset", "assets", "content", "render", "audio"):
                continue
            info = entry.get("fields", {})
            target = info.get("path") or info.get("name") or message
            detail = message + (" · " + str(info["error"]) if info.get("error") else "")
            emit("runtime." + category, str(target), 0, detail,
                 severity="error" if entry["level"] in ("ERROR", "FATAL") else "warning")


def confirm(options, rows, report, size):
    state = report["scenes"][-1]["state"]
    if options.get("resolutions", size) != size:
        raise ValueError(f"Expected resolution {options['resolutions']}, observed {size}")
    if "locales" in options:
        locale = options["locales"]
        if report.get("localization", {}).get("locale") != ("en-XA" if locale == "pseudo" else locale):
            raise ValueError(f"Unconfirmed locale {locale}")
    if "ui_scales" in options and state.get("ui_scale") != options["ui_scales"]:
        raise ValueError("Expected ui_scale in scene report")
    if "graphics" in options and state.get("graphics", {}).get("requested") != options["graphics"]:
        raise ValueError("Expected requested graphics preset in scene report")
    for key, kind, field in (("cameras", "camera_path", "path"), ("inputs", "input", "route")):
        if key in options and options[key] != "idle" and not any(
                r["kind"] == kind and r[field] == options[key] for r in rows):
            raise ValueError(f"Player did not apply {options[key]}")


class Findings:
    def __init__(self, spec):
        self.items = {}
        self.suppress = {(s["code"], s["target"]): s["reason"] for s in spec.get("suppress", [])}
        self.level = LEVELS.index(spec.get("fail_on", "error"))

    def emit(self, code, target, frame, detail, rect=None, parent=None, score=1, severity="warning"):
        key = code, target
        old = self.items.get(key)
        if old and (LEVELS.index(old["severity"]), old["score"]) > (LEVELS.index(severity), score):
            old["hits"] += 1
            return
        reason = self.suppress.get(key)
        self.items[key] = dict(code=code, target=target, frame=frame, detail=detail, rect=rect, parent=parent,
                               score=score, severity=severity, hits=1 if not old else old["hits"]+1,
                               suppressed=reason, blocking=not reason and LEVELS.index(severity) >= self.level)

    def sorted(self):
        return sorted(self.items.values(), key=lambda r: (r["blocking"], not r["suppressed"],
                      LEVELS.index(r["severity"]), r["score"]), reverse=True)


def inspect(work, case, options, found, limits):
    rows, frames, probe = trace(work, case["frames"])
    report = common.read_json(work / "run.json")
    window = [frames[-1]["width"], frames[-1]["height"]]
    confirm(options, rows, report, window)
    with (work / f"frame-{case['frames']}.png").open("rb") as src:
        header = src.read(24)
    if len(header) != 24 or not header.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ValueError("Invalid audit image")
    size = list(struct.unpack(">II", header[16:]))
    if size != [probe["width"], probe["height"]]:
        raise ValueError("Probe and saved image have different dimensions")
    spec = case["audit"]
    checks = spec["checks"]
    runtime_diagnostics(work, found.emit)
    if "ui" in checks:
        audit_ui.analyze(rows, found.emit, size, options.get("inputs"))
    for entry in report.get("localization", {}).get("missing_text", []):
        found.emit("ui.missing_text", str(entry), case["frames"], "Missing translation", severity="error")
    if report.get("ui_overflow") and not any(k == "ui.text_overflow" for k, _ in found.items):
        for entry in report["ui_overflow"]:
            found.emit("ui.text_overflow", str(entry.get("widget", "text")), case["frames"], str(entry),
                       severity="error")
    if "render" in checks or "scene" in checks:
        audit_scene.analyze(rows, probe, found.emit, limits, checks)
    if "render" in checks and case["frames"] >= 4:
        audit_scene.temporal(work, case["frames"], found.emit, limits)
    signals(frames, spec, found.emit, limits)
    return size, probe


def launch(play, binary, env, work, case):
    # A route can change preferences or save progress. Neither its replay nor
    # subsequent timing passes should inherit those writes.
    with tempfile.TemporaryDirectory(prefix="kin-audit-") as directory:
        profile = {k: directory for k in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "XDG_DATA_HOME",
                                           "XDG_CONFIG_HOME", "XDG_CACHE_HOME")}
        play(binary, {**env, **profile}, work, case, True)


def run(binary, env, folder, case, item, play):
    spec = case["audit"]
    variants_out = item["audit"] = []
    for index, (args, extra, options) in enumerate(variants(spec), 1):
        work = folder / f"audit-{index}"
        final = case["frames"]
        captures = {1, final}
        if "render" in spec["checks"]:
            captures.update(range(max(1, final-3), final))
        sample = dict(case, args=case["args"]+args, audit_env=extra, capture_frames=sorted(captures))
        result = dict(directory=work.name, variant=options, args=sample["args"], seed=case["seed"], checks=spec["checks"])
        variants_out.append(result)
        launch(play, binary, env, work, sample)
        found, limits = Findings(spec), set()
        size, probe = inspect(work, case, options, found, limits)
        result["size"] = size
        replay = sorted({r["frame"] for r in found.sorted()[:16] if 0 < r["frame"] < final} - captures)
        flicker = max((e for e in probe["events"] if e["kind"] == "flicker"),
                      key=lambda e: e["peak_delta"], default=None)
        pixel = None
        if "scene" in spec["checks"] and flicker:
            r = flicker["rect"]
            pixel = [r[k] for k in "xywh"]
            extra = dict(extra, KIN_AUDIT_PIXEL=f'{(r["x"]+r["w"]/2)/size[0]},{(r["y"]+r["h"]/2)/size[1]}')
            result["pick"] = extra["KIN_AUDIT_PIXEL"]
            replay = sorted(set(replay) | {flicker["peak_frame"]})
        if replay or pixel:
            evidence = work / "replay"
            launch(play, binary, env, evidence, dict(sample, capture_frames=replay or [final], audit_env=extra))
            if pixel:
                rows, _, _ = trace(evidence, final)
                audit_scene.picks(rows, pixel, found.emit, limits)
        for finding in found.items.values():
            frame = finding["frame"]
            capture = work / f"frame-{frame}.png"
            if frame in replay:
                capture = work / "replay" / capture.name
            if frame > 0 and capture.is_file():
                finding["image"] = capture.relative_to(folder).as_posix()
        audit_ui.check_contrast(folder, found.items, limits)
        result.update(findings=found.sorted(), limits=sorted(limits))
        for finding in result["findings"]:
            if finding["blocking"]:
                when = f'frame {finding["frame"]}' if finding["frame"] else "runtime log"
                item["failures"].append(f'{work.name} {when} {finding["code"]} on {finding["target"]}')
        common.write_json(work / "findings.json", result)
