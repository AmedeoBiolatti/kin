"""Deterministic game captures and independent timing passes for verify_game."""
import json
import math
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile

from eval.kineval import common, metrics
from automation.kintest import runner
from eval.kineval.report import paired_change
from package_checks import renderer_event, sha
from report_game_assets import fields
import game_audit

BUDGETS = ("startup_ms", "frame_p95_ms", "frame_p99_ms", "frame_max_ms", "ram_mb",
           "gpu_resources_mb", "package_mb", "ram_growth_mb", "gpu_growth_mb", "hitches",
           "pipeline_prewarm_ms", "pipeline_creation_ms", "allocation_failures")
VISUAL = ("channel_tolerance", "max_changed_pixels", "min_ssim", "max_temporal_error_levels")


def limits(values):
    fields(values, BUDGETS, "game budgets")
    return {key: common.number(value, key, 0) for key, value in values.items()}


def cases(config):
    fields(config, ("schema", "references", "cases", "budgets", "max_regression_percent", "user_data"), "quality suite")
    if type(config.get("user_data", False)) is not bool:
        raise ValueError("user_data must be boolean")
    if config.get("schema") != "kin.game-quality/1" or not isinstance(config.get("cases"), list) or not config["cases"]:
        raise ValueError("Expected kin.game-quality/1 with named cases")
    defaults = limits(config.get("budgets", {}))
    seen = set()
    for case in config["cases"]:
        fields(case, ("name", "scene", "camera", "args", "seed", "frames", "capture_frames", "warmup_frames",
                      "repeats", "timeout_seconds", "budgets", "windows", "fps", "cache", "hitch_ms",
                      "expect", "steps", "audit", *VISUAL), "quality case")
        name = common.identifier(case["name"])
        if name.casefold() in seen:
            raise ValueError(f"Duplicate case {name}")
        seen.add(name.casefold())
        if not isinstance(case["scene"], str) or not case["scene"].strip():
            raise ValueError(f"{name} needs a scene name")
        if "camera" in case:
            common.identifier(case["camera"])
        args = case.get("args", [])
        reserved = {"--headless", "--frames", "--render", "--report", "--seed", "--screenshot", "--camera",
                    "--profile", "--log", "--server", "--inspect", "--probe-render", "--probe-fail"}
        if not isinstance(args, list) or any(not isinstance(a, str) or a.split("=")[0] in reserved for a in args):
            raise ValueError(f"{name} needs a list of game-specific arguments")
        frames = common.number(case["frames"], "frames", 1, 2**31 - 1, integer=True)
        captures = case.get("capture_frames", [])
        if (not isinstance(captures, list) or any(type(i) is not int or not 1 <= i <= frames for i in captures)
                or captures != sorted(set(captures))):
            raise ValueError(f"{name} needs unique increasing capture frames within the run")
        budgets = {**defaults, **limits(case.get("budgets", {}))}
        cache = case.get("cache", "default")
        if cache not in ("cold", "warm", "default") or ("pipeline_prewarm_ms" in budgets and cache != "warm"):
            raise ValueError("Use default, cold or warm cache. Pipeline prewarm requires warm cache")
        windows = {}
        if not isinstance(case.get("windows", []), list):
            raise ValueError(f"{name} needs a list of measurement windows")
        for window in case.get("windows", []):
            fields(window, ("name", "first", "last", "every", "max_ms"), "measurement window")
            key = "window." + common.identifier(window["name"]) + ".max_ms"
            if key in windows:
                raise ValueError(f"Duplicate measurement window {key}")
            first = common.number(window["first"], "first", 1, frames, True)
            last = common.number(window["last"], "last", first, frames, True)
            every = common.number(window.get("every", frames), "every", last - first + 1, integer=True)
            windows[key] = (first, last, every)
            budgets[key] = common.number(window["max_ms"], "max_ms", 0)
        expect = case.get("expect", [])
        if not isinstance(expect, list):
            raise ValueError("expect requires a list of conditions on the run report")
        for condition in expect:
            fields(condition, ("path", "op", "value", "tolerance"), "report assertion")
            runner.check_scenario(dict(schema="kin.scenario/1", name=name,
                                       steps=[dict(expect=dict(condition, observe="report"))]))
        steps = case.get("steps", [])
        if "steps" in case:
            runner.check_scenario(dict(schema="kin.scenario/1", name=name, steps=steps))
        audit = game_audit.validate(case["audit"], frames, args) if "audit" in case else None
        if not captures and (not (budgets or expect or steps or audit) or any(key in case for key in VISUAL)):
            raise ValueError(f"{name} needs captures, performance budgets, gameplay checks or an audit")
        if "max_temporal_error_levels" in case and len(captures) < 2:
            raise ValueError(f"{name} needs multiple captures for temporal comparison")
        yield dict(name=name, scene=case["scene"], camera=case.get("camera"), args=args, windows=windows,
                   expect=expect, steps=steps, cache=cache, hitch_ms=common.number(case.get("hitch_ms", 50), "hitch_ms", 0),
                   fps=common.number(case.get("fps", 60), "fps", .001),
                   seed=common.number(case.get("seed", 7), "seed", 0, 2**64 - 1, integer=True),
                   frames=frames, capture_frames=captures, budgets=budgets, audit=audit,
                   warmup=common.number(case.get("warmup_frames", 0), "warmup_frames", 0, frames - 1, integer=True),
                   repeats=common.number(case.get("repeats", 1), "repeats", 1, 100, integer=True),
                   timeout=common.number(case.get("timeout_seconds", 300), "timeout_seconds", 1),
                   channel_tolerance=common.number(case.get("channel_tolerance", 0), "channel_tolerance", 0, 255, True),
                   max_changed_pixels=common.number(case.get("max_changed_pixels", 0), "max_changed_pixels", 0, integer=True),
                   min_ssim=common.number(case.get("min_ssim", -1), "min_ssim", -1, 1),
                   max_temporal_error_levels=common.number(case.get("max_temporal_error_levels", 510),
                                                           "max_temporal_error_levels", 0, 510))


def measure(path, case):
    rows = common.rows(path)
    if len(rows) != case["frames"]:
        raise ValueError(f"Expected {case['frames']} telemetry rows, got {len(rows)}")
    work = []
    for frame, row in enumerate(rows):
        if (row.get("schema") != "kin.eval-frame/1" or row.get("view") != "main" or
                type(row.get("frame")) is not int or row["frame"] != frame):
            raise ValueError(f"Missing or out-of-order main view frame {frame}")
        work.append(common.number(row["cpu"]["work_ms"], "work_ms", 0))
    times = sorted(work[case["warmup"]:])
    result = {"frame_p95_ms": times[math.ceil(.95 * (len(times) - 1))],
              "frame_p99_ms": times[math.ceil(.99 * (len(times) - 1))], "frame_max_ms": times[-1]}
    for key, (first, last, every) in case["windows"].items():
        result[key] = max(max(work[first - 1 + i:last + i]) for i in range(0, len(work) - first + 1, every))
    if "startup_ms" in rows[0]:
        result["startup_ms"] = common.number(rows[0]["startup_ms"], "startup_ms", 0)
    for name, key in [("ram_mb", "peak_rss_bytes"), ("gpu_resources_mb", "peak_owned_bytes")]:
        if key in rows[-1]["memory"]:
            peak = max(common.number(r["memory"][key], key, 0) for r in rows)
            result[name] = peak / 1048576
    result["hitches"] = sum(t > case["hitch_ms"] for t in times)
    if "pipeline_prewarm_ms" in rows[0]:
        result["pipeline_prewarm_ms"] = common.number(rows[0]["pipeline_prewarm_ms"], "pipeline_prewarm_ms", 0)
    if "allocation_failures" in rows[-1]["memory"]:
        result["allocation_failures"] = common.number(rows[-1]["memory"]["allocation_failures"], "failures", 0)
    for metric, field in (("ram_growth_mb", "rss_bytes"), ("gpu_growth_mb", "owned_bytes")):
        if metric == "gpu_growth_mb" and "gpu_resources_mb" not in result:
            continue
        if len(times) > 1 and field in rows[-1]["memory"]:
            start = common.number(rows[case["warmup"]]["memory"][field], field, 0)
            end = common.number(rows[-1]["memory"][field], field, 0)
            result[metric] = max(0, end - start) / 1048576
    return result


def compare_frames(case, folder, approved, failures):
    try:
        import numpy as np
        from PIL import Image
    except ImportError as error:
        raise ValueError("Visual comparison needs Pillow and NumPy on the verification host") from error
    refs, actual = [], []
    pixels = 0
    for frame in case["capture_frames"]:
        name = f"frame-{frame}.png"
        with Image.open(approved / name, formats=["PNG"]) as ref, Image.open(folder / name, formats=["PNG"]) as test:
            if ref.size != test.size:
                raise ValueError(f"{name} dimensions differ from the approved frame")
            pixels += ref.width * ref.height
            if pixels > 128_000_000:
                raise ValueError("Too many pixels in a single visual sequence")
        refs.append(metrics.transform(approved / name, {"kind": "srgb"}))
        actual.append(metrics.transform(folder / name, {"kind": "srgb"}))
    mode = "moving" if len(refs) > 1 else "still"
    score, _ = metrics.compare(refs, actual, case["fps"], mode, ())
    for index, frame in enumerate(case["capture_frames"]):
        row = score["per_frame"][index]
        delta = np.abs(actual[index].astype(np.int16) - refs[index])
        mask = delta.max(axis=2) > case["channel_tolerance"]
        count = int(mask.sum())
        row.update(frame=frame, changed_pixels=count, reference_sha256=sha(approved / f"frame-{frame}.png"))
        shutil.copyfile(approved / f"frame-{frame}.png", folder / f"reference-{frame}.png")
        if count:
            Image.fromarray(mask.astype(np.uint8) * 255).save(folder / f"diff-{frame}.png")
        if count > case["max_changed_pixels"] or row["ssim"] < case["min_ssim"]:
            failures.append(f"frame {frame}: {count} changed pixels, SSIM {row['ssim']:.6f}")
    temporal = score["summary"].get("temporal_error_levels", 0)
    if temporal > case["max_temporal_error_levels"]:
        failures.append(f"temporal error {temporal:.4f} exceeds {case['max_temporal_error_levels']}")
    return score


def check_report(run, conditions, auditing=False):
    if not auditing and run.get("ui_overflow"):
        raise ValueError(f"UI overflow: {run['ui_overflow'][0]}")
    if not auditing and run.get("localization", {}).get("missing_text"):
        raise ValueError("Missing localization keys in gameplay")
    for condition in conditions:
        path = condition.get("path", "")
        actual = runner.pointer(run, path)
        if not runner.matches(actual, condition):
            found = "<missing>" if actual is runner.MISSING else repr(actual)[:160]
            raise ValueError(f"Expected {condition}, got {found}")


def drive(binary, env, folder, case):
    plan = folder / "scenario.json"
    steps = [*case["steps"], {"expect": {"observe": "scene.current", "path": "/name", "value": case["scene"]}}]
    common.write_json(plan, dict(schema="kin.scenario/1", name=case["name"], seed=case["seed"], steps=steps))
    tool = Path(__file__).resolve().parent / "automation" / "kin_test.py"
    args = [*case["args"]]
    if case["camera"]:
        args.append("--camera=" + case["camera"])
    with (folder / "scenario.log").open("wb") as stream:
        proc = subprocess.run([sys.executable, "-B", str(tool), "run", str(plan), "--out", str(folder / "gameplay"),
                               "--game", str(binary), *args], cwd=folder, env=env, stdout=stream,
                              stderr=subprocess.STDOUT, timeout=case["timeout"])
    if proc.returncode:
        raise ValueError("Driven gameplay failed. Check scenario.log and gameplay/result.json")


def play(binary, env, work, case, capture):
    work.mkdir()
    flags = [*case["args"], "--headless", "--render", f"--frames={case['frames']}", f"--seed={case['seed']}",
             "--report=run.json"]
    if case["camera"]:
        flags.append("--camera=" + case["camera"])
    extra = ({"KIN_EVAL_CAPTURE_FRAMES": ",".join(map(str, case["capture_frames"]))} if capture
             else {"KIN_EVAL_FRAME_LOG": "frames.jsonl"})
    if "audit_env" in case:
        flags.append("--probe-render=probe.json")
        extra.update(case["audit_env"])
    outcome = dict(schema="kin.game-session/1", case=case["name"], package_sha256=case["package_sha256"],
                   suite_sha256=case["suite_sha256"], exit_code=None)
    try:
        with (work / "process.log").open("wb") as log:
            proc = subprocess.run([str(binary), *flags], cwd=work, timeout=case["timeout"],
                                  env={**env, **extra, "KIN_LOG_FILE": str(work / "player.log")},
                                  stdout=log, stderr=subprocess.STDOUT)
            outcome["exit_code"] = proc.returncode
    except subprocess.TimeoutExpired:
        outcome["timeout"] = True
        raise
    finally:
        common.write_json(work / "session.json", outcome)
    if proc.returncode:
        raise ValueError(f"Game exited with {proc.returncode} in {work}")
    expected = "SDL_GPU" if env["KIN_RENDER_BACKEND"] == "gpu" else "software"
    found = False
    device = None
    for path in (work / "process.log", work / "player.log"):
        if path.is_file():
            with path.open(encoding="utf-8", errors="replace") as stream:
                for line in stream:
                    line = renderer_event(line)
                    found |= f"renderer created backend={expected}" in line
                    if "3D views available device=" in line:
                        device = line.split("3D views available device=", 1)[1].split(" depth_bits=")[0].strip()
    if not found:
        raise ValueError(f"Expected {expected} backend in {work}")
    run = common.read_json(work / "run.json")
    if (run.get("schema") != "kin.run_report/1" or run.get("status") != "ok" or
            run.get("frames") != case["frames"] or run.get("seed") != case["seed"]):
        raise ValueError("Game did not complete the requested frame count and seed")
    if not run.get("scenes") or run["scenes"][-1]["name"] != case["scene"]:
        raise ValueError(f"Expected active scene {case['scene']}")
    if case["camera"] and run["scenes"][-1]["state"].get("camera") != case["camera"]:
        raise ValueError(f"Game did not confirm camera {case['camera']}")
    if case.get("require_physical") and (not device or
            run["scenes"][-1]["state"].get("graphics", {}).get("software") is not False):
        raise common.Unsupported("A confirmed physical GPU is required")
    check_report(run, case["expect"], "audit_env" in case)
    return device


def check_budgets(case, measurements, previous, threshold, failures):
    summary = {}
    for key, limit in case["budgets"].items():
        if not all(key in run for run in measurements):
            failures.append(f"no measurement available for {key}")
            continue
        values = [run[key] for run in measurements]
        median = statistics.median(values)
        row = summary[key] = dict(limit=limit, worst=max(values), median=median)
        if max(values) > limit:
            failures.append(f"{key} {max(values):.4f} exceeds {limit}")
        if previous is not None:
            base = common.number(previous[key]["median"], "baseline " + key, 0)
            row.update(baseline=base, change_percent=(100 * (median / base - 1) if base else None))
            if median > base * (1 + threshold / 100):
                failures.append(f"{key} median {median:.4f} exceeds baseline {base:.4f} by more than {threshold}%")
    return summary


def trial(player, case, work, item):
    with tempfile.TemporaryDirectory(prefix="kin-cache-") as directory:
        return timed_launch(player, case, work, item, Path(directory))


def timed_launch(player, case, work, item, cache):
    binary, env, archive = player
    if case["cache"] != "default":
        env = dict(env, KIN_EVAL_PIPELINE_FILE=str(cache / "pipelines.txt"), XDG_CACHE_HOME=str(cache),
                   MESA_SHADER_CACHE_DIR=str(cache), __GL_SHADER_DISK_CACHE_PATH=str(cache))
        if case["cache"] == "warm":
            play(binary, env, work.with_name(work.name + "-prime"), case, False)
    if "pipeline_creation_ms" in case["budgets"]:
        env = dict(env, KIN_LOG_LEVEL="debug")
    device = play(binary, env, work, case, False)
    if item.setdefault("device", device) != device:
        raise ValueError("Renderer device changed between trials")
    measured = measure(work / "frames.jsonl", case)
    if "pipeline_creation_ms" in case["budgets"]:
        with (work / "player.log").open(encoding="utf-8") as log:
            events = (json.loads(line) for line in log)
            times = [common.number(float(e["fields"]["ms"]), "pipeline ms", 0) for e in events
                     if e.get("category") == "render" and e.get("message") == "pipeline created"]
        if times:
            measured.update(pipeline_creation_ms=sum(times), pipelines_created=len(times))
    measured["package_mb"] = archive.stat().st_size / 1048576
    return measured


def comparison(reference, candidate, threshold):
    if len(reference) != len(candidate) or len(candidate) < 3:
        return dict(status="inconclusive", reason="Need at least three complete pairs")
    if any(v == 0 for v in reference):
        if all(v == 0 for v in reference + candidate):
            return dict(status="passed", runs=len(reference), percent=0)
        if all(v == 0 for v in reference) and all(v > 0 for v in candidate):
            return dict(status="regressed", reason="Consistently positive against zero")
        return dict(status="inconclusive", reason="Intermittent zero baseline")
    delta = paired_change(dict(enumerate(reference)), dict(enumerate(candidate)))
    low, high = delta["interval_percent"]
    status = "regressed" if low > threshold + 1e-10 else "passed" if high <= threshold + 1e-10 else "inconclusive"
    return dict(delta, status=status, threshold_percent=threshold)


def benchmark(candidate, opponent, case, folder, item, previous, threshold):
    failures = item["failures"]
    name = case["name"]
    for index in range(case["repeats"]):
        players = [("run", candidate, item["runs"])]
        if opponent:
            players.append(("base", opponent, item.setdefault("baseline_runs", [])))
            if index % 2 == 0:
                players.reverse()
        for label, player, rows in players:
            trial_case = dict(case, package_sha256=case.get("baseline_sha256")) if label == "base" else case
            rows.append(trial(player, trial_case, folder / f"{label}-{index + 1}", item))
    if previous is not None and previous["cases"][name].get("device") != item["device"]:
        raise ValueError("Renderer device differs from the baseline")
    prior = previous["cases"][name]["budgets"] if previous is not None else None
    summary = item["budgets"] = check_budgets(case, item["runs"], prior, threshold, failures)
    regressed = bool(failures)
    for metric in case["budgets"]:
        group = item.get("baseline_runs", [])
        if metric not in summary or any(metric not in row for row in group):
            raise common.Unsupported("Missing counter " + metric)
        if opponent:
            change = comparison([r[metric] for r in group], [r[metric] for r in item["runs"]], threshold)
            summary[metric]["comparison"] = change
            if change["status"] != "passed":
                failures.append(f"{metric} paired comparison {change['status']}")
                if change["status"] == "inconclusive":
                    item["unstable"] = True
                else:
                    regressed = True
    if regressed:
        item["status"] = "regressed"
    elif item.get("unstable"):
        item["status"] = "inconclusive"


def run_suite(binary, env, identity, args, report, opponent=None):
    try:
        config = common.read_json(args.quality)
        scenarios = list(cases(config))
        if args.record and not any(case["capture_frames"] for case in scenarios):
            raise ValueError("Recording requires a case with capture frames")
        threshold = common.number(config.get("max_regression_percent", 5), "max_regression_percent", 0)
        base = args.quality_out or args.archive.parent / "quality"
        base.mkdir(parents=True, exist_ok=True)
        output = Path(tempfile.mkdtemp(prefix="run-", dir=base)).resolve()
        print(f"Quality artifacts: {output}", flush=True)
        key = dict(target=identity["target"], system=platform.system(), architecture=platform.machine(),
                   backend=report["run"]["backend"], hardware=args.hardware,
                   suite=common.fingerprint(config))
        result = report["quality"] = dict(**key, suite_sha256=sha(args.quality), directory=str(output),
                                         recording=args.record, cases={})
        shutil.copyfile(args.quality, output / "suite.json")
        if sha(output / "suite.json") != result["suite_sha256"] or (
                "quality_sha256" in identity and result["suite_sha256"] != identity["quality_sha256"]):
            raise ValueError("Quality suite changed during verification")
        previous = None
        if opponent:
            if not any(case["budgets"] for case in scenarios):
                raise ValueError("Paired comparisons require performance budgets")
            result["baseline_sha256"] = sha(opponent[2])
        if args.baseline:
            baseline = common.read_json(args.baseline)
            previous = baseline.get("quality") if isinstance(baseline, dict) else None
            if (not isinstance(previous, dict) or baseline.get("status") != "passed" or
                    baseline.get("schema") != "kin.game-verification/1" or not args.hardware or
                    any(previous.get(k) != v for k, v in key.items())):
                raise ValueError("Baseline must have passed on the same hardware, platform, game, backend and suite")
            result["baseline_sha256"] = baseline["package_sha256"]
        refs = getattr(args, "references", None) or args.quality.parent / config.get("references", "references")
        if not args.record and (("quality_sha256" in identity and any(c["capture_frames"] for c in scenarios))
                                or getattr(args, "references", None) or getattr(args, "reference_sha256", None)
                                or (refs / "approved.json").exists()):
            from game_references import validate
            result["references"] = validate(refs, args.reference_sha256, key, scenarios)
        for case in scenarios:
            case.update(package_sha256=report.get("package_sha256"), suite_sha256=result["suite_sha256"],
                        baseline_sha256=result.get("baseline_sha256"))
            case["require_physical"] = getattr(args, "require_physical_gpu", False)
            name = case["name"]
            folder = output / name
            failures = []
            item = result["cases"][name] = dict(failures=failures, runs=[])
            folder.mkdir()
            try:
                if case["steps"] and not args.record:
                    drive(binary, env, folder, case)
                    item["gameplay"] = "passed"
                if case["audit"] and not args.record:
                    game_audit.run(binary, env, folder, case, item, play)
                if case["expect"] and not (case["budgets"] or case["capture_frames"] or case["audit"] or args.record):
                    play(binary, env, folder / "check", case, False)
                if case["budgets"] and not args.record:
                    benchmark((binary, env, args.archive), opponent, case, folder, item, previous, threshold)
                if case["capture_frames"]:
                    work = folder / "capture"
                    play(binary, env, work, case, True)
                    item["captures"] = {}
                    for frame in case["capture_frames"]:
                        image = f"frame-{frame}.png"
                        with (work / image).open("rb") as stream:
                            if stream.read(8) != b"\x89PNG\r\n\x1a\n":
                                raise ValueError(f"Invalid capture {image}")
                        shutil.move(work / image, folder / image)
                        item["captures"][image] = sha(folder / image)
                    if not args.record:
                        prior_failures = len(failures)
                        item["score"] = compare_frames(case, folder, refs / name, failures)
                        if len(failures) > prior_failures:
                            item["status"] = "regressed"
            except common.Unsupported as error:
                item["status"] = "unsupported"
                failures.append(str(error))
            except (OSError, common.EvalError, ValueError, subprocess.SubprocessError, KeyError, TypeError) as error:
                item["status"] = "failed"
                failures.append(str(error))
            if failures and item.get("status", "passed") == "passed":
                item["status"] = "regressed"
            item.setdefault("status", "recorded" if args.record else "passed")
            for message in failures:
                report["diagnostics"].append(dict(severity="error", code="quality", path=name, message=message))
        statuses = {item["status"] for item in result["cases"].values()}
        result["status"] = next(s for s in ("failed", "regressed", "unsupported", "inconclusive", "recorded", "passed")
                                if s in statuses)
    except common.EvalError as error:
        raise ValueError(str(error)) from error
