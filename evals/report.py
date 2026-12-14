#!/usr/bin/env python3
# Turn one eval run's grades and the builders' measurements into a Markdown comparison.
#   python3 evals/report.py RUN_DIR      (reads RUN_DIR/manifest.json, RUN_DIR/metrics.json, RUN_DIR/grades/APP-LANG.json)
# metrics.json: {"APP-LANG": {"duration_ms": N, "total_tokens": N, "tool_uses": N, "status": "finished|stopped|failed"}, ...}
# Writes RUN_DIR/report.md (printed) and RUN_DIR/results-rows.md (rows for evals/results.md).
import json, os, sys

def main():
    run = sys.argv[1]
    man = json.load(open(os.path.join(run, "manifest.json")))
    mp = os.path.join(run, "metrics.json"); met = json.load(open(mp)) if os.path.exists(mp) else {}
    rows, apps = [], []
    for j in man["jobs"]:
        k = f"{j['app']}-{j['lang']}"; gp = os.path.join(run, "grades", k + ".json")
        g = json.load(open(gp)) if os.path.exists(gp) else None; m = met.get(k, {})
        if j["app"] not in apps: apps.append(j["app"])
        rows.append((j, g, m))
    out = [f"# Pure evals, run {man['run']}", "", f"Commit `{man['commit'][:12]}`. Same spec, brief and model for every language; graded by the hidden black-box tests.", ""]
    out += ["| App | Language | Tests passed | Requirements met | Wall time | Tokens | Tool calls | Code lines | Build | Notes |", "|---|---|---|---|---|---|---|---|---|---|"]
    for j, g, m in rows:
        if g:
            s = g["summary"]; t = f"{s['tests_passed']}/{s['tests_total']}"; r = f"{s['requirements_met']}/{s['requirements_total']}"
            loc = str(g["size"]["lines"]); b = "none" if g["build"] is None else (f"{g['build']['seconds']} s" if g["build"]["code"] == 0 else "FAILED")
            notes = []
            if g.get("contamination"): notes.append("CONTAMINATED: " + ", ".join(g["contamination"][:3]))
            if g.get("error"): notes.append(g["error"])
        else:
            t = r = loc = b = "-"; notes = ["not graded"]
        if m.get("status") and m["status"] != "finished": notes.append(m["status"])
        mins = f"{m['duration_ms'] / 60000:.1f} min" if "duration_ms" in m else "-"
        tok = f"{m['total_tokens'] / 1000:.0f}k" if "total_tokens" in m else "-"
        out.append(f"| {j['app']} | {j['lang']} | {t} | {r} | {mins} | {tok} | {m.get('tool_uses', '-')} | {loc} | {b} | {'; '.join(notes)} |")
    out.append("")
    for app in apps:
        fails = [(j["lang"], [x for x in g["tests"] if not x["ok"]]) for j, g, _ in rows if j["app"] == app and g]
        if any(f for _, f in fails):
            out += [f"## {app}: failed tests", ""]
            for lang, fs in fails:
                for x in fs: out.append(f"- **{lang}** `{x['name']}` ({', '.join(x['requirements'])}): {x['detail'][:240].replace(chr(10), ' ')}")
            out.append("")
    rows_md = []
    for j, g, m in rows:
        s = g["summary"] if g else None
        rows_md.append(f"| {man['run']} | `{man['commit'][:9]}` | {j['app']} | {j['lang']} | "
                       f"{s and str(s['tests_passed']) + '/' + str(s['tests_total']) or '-'} | {s and str(s['requirements_met']) + '/' + str(s['requirements_total']) or '-'} | "
                       f"{('%.1f min' % (m['duration_ms'] / 60000)) if 'duration_ms' in m else '-'} | {('%.0fk' % (m['total_tokens'] / 1000)) if 'total_tokens' in m else '-'} | "
                       f"{m.get('tool_uses', '-')} | {g['size']['lines'] if g else '-'} |")
    open(os.path.join(run, "results-rows.md"), "w").write("\n".join(rows_md) + "\n")
    text = "\n".join(out)
    open(os.path.join(run, "report.md"), "w").write(text + "\n"); print(text)

if __name__ == "__main__":
    main()
