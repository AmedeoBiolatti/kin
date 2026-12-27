"""An offline companion to the verification receipt, stored alongside the evidence."""
from html import escape
import json
import shlex
from urllib.parse import quote

from eval.kineval import common


def text(value):
    return escape(str(value))


def audit_page(name, result):
    base = quote(name + "/" + result["directory"])
    findings = result.get("findings", [])
    page = [f'<h3>{text(result["directory"])} · {len(findings)} findings</h3>',
            f'<p>Seed {text(result["seed"])} · {text(json.dumps(result["variant"]))}</p>']
    if "findings" not in result:
        return "".join(page) + "<p>Incomplete pass</p>"
    page.append(f'<a href="{base}/findings.json">Findings</a> · <a href="{base}/probe.json">Render probe</a> · '
                f'<a href="{base}/audit.jsonl">Frame trace</a>')
    for limit in result["limits"]:
        page.append(f'<p>Coverage · {text(limit)}</p>')
    width, height = result["size"]
    for row in findings:
        level = "suppressed" if row["suppressed"] else row["severity"]
        color = "error" if row["blocking"] else "inconclusive" if level == "warning" else ""
        when = f'frame {row["frame"]}' if row["frame"] else "runtime log"
        page.append(f'<details><summary class="{color}">{text(level)} · {text(row["code"])} · '
                    f'{text(row["target"])} · {when} · {row["hits"]} hits</summary>'
                    f'<p>{text(row["detail"])}</p>')
        if row["suppressed"]:
            page.append(f'<p>Suppressed · {text(row["suppressed"])}</p>')
        if "image" in row:
            path = quote(name + "/" + row["image"])
            page.append(f'<a href="{path}">Open frame {row["frame"]}</a>')
            rect = row["rect"]
            if rect and min(rect[2:]) > 0:
                x, y, w, h = rect
                pad = max(24, .3*max(w, h))
                box = f"{x-pad:g} {y-pad:g} {w+2*pad:g} {h+2*pad:g}"
                page.append('<p>Red marks the finding. Green marks the comparison bounds.</p>'
                            f'<svg width="100%" style="max-height:370px" viewBox="{box}">'
                            f'<image href="{path}" width="{width}" height="{height}"/>')
                for bounds, stroke in ((row["parent"], "#43efaf"), (rect, "#ff5040")):
                    if bounds:
                        x, y, w, h = bounds
                        page.append(f'<rect x="{x:g}" y="{y:g}" width="{max(0,w):g}" height="{max(0,h):g}" '
                                    f'fill="none" stroke="{stroke}" vector-effect="non-scaling-stroke" stroke-width="2"/>')
                page.append("</svg>")
        page.append("</details>")
    return "".join(page)


def write_report(report, root):
    common.write_json(root / "verification.json", report)
    quality = report.get("quality", {})
    title = text(report.get("target", "Game")) + " · " + text(report["status"])
    page = [f"""<!doctype html><html lang="en"><meta charset="utf-8"><title>{title}</title>
<meta name="viewport" content="width=device-width, initial-scale=1">
<style>
body{{background:#12181e;color:#e3edf6;font:16px/1.5 system-ui;max-width:1180px;margin:auto;padding:2vw;overflow-wrap:anywhere}}
section,details{{background:#1b2731;padding:1em;margin:1em 0;border-radius:8px}}
a,.passed{{color:#8ce4ca}} .error,.failed,.regressed{{color:#ff958a}} .inconclusive,.unsupported{{color:#ffcf80}}
td,th{{padding:.4em;text-align:left;border-bottom:1px solid #485767}} table{{width:100%}}
.pair{{display:flex;gap:8px}} .pair img{{width:49%;object-fit:contain}}
.wipe{{position:relative}} .wipe img{{display:block;width:100%}} .wipe img+img{{position:absolute;inset:0;clip-path:inset(0 50% 0 0)}}
input{{width:100%}} pre{{white-space:pre-wrap}}
</style><main><h1>{title}</h1>
<a href="verification.json">Verification JSON</a> · <a href="suite.json">Suite</a>
<p>{text(quality.get("system"))} · {text(quality.get("backend"))} · {text(quality.get("hardware") or "local")}</p>
<p>Quality · {text(quality.get("status", report["status"]))}</p>
<p>Package SHA-256 <code>{text(report["package_sha256"])}</code></p>"""]
    if quality.get("references"):
        page.append(f'<p>References · {text(quality["references"]["version"])} · '
                    f'<code>{text(quality["references"]["sha256"])}</code></p>')
    if quality.get("baseline_sha256"):
        page.append(f'<p>Baseline · <code>{text(quality["baseline_sha256"])}</code></p>')
    for row in report.get("diagnostics", []):
        page.append(f'<p class="error">{text(row["code"])} · {text(row["path"])} · {text(row["message"])}</p>')
    page.append("<details><summary>Package, runtime and reproduction command</summary><pre>" +
                text(shlex.join(report["command"])) + "\n" +
                text(json.dumps({k: v for k, v in report.items() if k not in ("quality", "command")}, indent=2))
                + "</pre></details>")
    for name, case in quality.get("cases", {}).items():
        folder = root / common.identifier(name)
        status = text(case.get("status", "failed"))
        page.append(f'<section><h2>{text(name)} · <span class="{status}">{status}</span></h2>')
        if case.get("device"):
            page.append(f'<p>{text(case["device"])}</p>')
        for result in case.get("audit", []):
            page.append(audit_page(name, result))
        if case.get("budgets"):
            page.append("<table><tr><th>Metric<th>Limit<th>Median<th>Worst<th>Change and 95% interval")
            for key, row in case["budgets"].items():
                delta = row.get("comparison", {})
                change = delta.get("status", "")
                if delta.get("interval_percent"):
                    lo, hi = delta["interval_percent"]
                    change += f' {delta["percent"]:+.2f}% [{lo:+.2f}, {hi:+.2f}]'
                elif row.get("change_percent") is not None:
                    change = f'{row["change_percent"]:+.2f}%'
                page.append(f'<tr><td>{text(key)}<td>{row["limit"]:g}<td>{row["median"]:.3f}'
                            f'<td>{row["worst"]:.3f}<td>{text(change)}')
            page.append("</table>")
        for file in case.get("captures", {}):
            frame = file[6:-4]
            actual = f'{name}/{file}'
            reference = f'{name}/reference-{frame}.png'
            diff = f'{name}/diff-{frame}.png'
            page.append(f'<h3>Frame {text(frame)}</h3>')
            if (root / reference).is_file():
                pair = f'<img src="{reference}" alt="Reference"><img src="{actual}" alt="Candidate">'
                page.append(f'<p>Reference · Candidate</p><div class="pair">{pair}</div>'
                            f'<details><summary>Compare with slider</summary><div class="wipe">{pair}</div>'
                            '<input aria-label="Reveal candidate" type="range" min="0" max="100" value="50" '
                            'oninput="this.previousElementSibling.lastChild.style.clipPath=\'inset(0 \'+(100-this.value)+\'% 0 0)\'"></details>')
                if (root / diff).is_file():
                    page.append(f'<a href="{diff}">Changed pixels</a>')
            else:
                page.append(f'<img width="100%" src="{actual}" alt="Candidate">')
        page.append("<details><summary>Measurements and artifacts</summary><pre>" +
                    text(json.dumps(case, indent=2)) + "</pre>")
        for path in sorted(folder.rglob("*")):
            if path.suffix in (".log", ".json", ".jsonl", ".xml", ".png") and path.is_file():
                url = quote(path.relative_to(root).as_posix())
                page.append(f'<a href="{url}">{text(path.relative_to(folder))}</a><br>')
        page.append("</details></section>")
    (root / "index.html").write_text("\n".join(page) + "</main></html>", encoding="utf-8")
