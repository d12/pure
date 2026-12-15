#!/usr/bin/env python3
# Make the builders' workspaces for one eval run.
#   python3 evals/prepare.py [--root /tmp/pure-evals] [--run ID] [--apps ledger,tasks-api,shopping-list] [--langs pure,rust,python]
# For each app x language: ROOT/RUN/APP-LANG/ (a fresh git repository holding SPEC.md and BRIEF.md; the submission is
# built here). A change app (apps/NAME-changes/ with changes.md) instead starts from its base/LANG/ code, an earlier
# builder's passing submission, with the base app's spec as SPEC.md, CHANGES.md, and brief-change.md as the brief. Pure builders also get ROOT/RUN/toolchains/APP/: this repository's committed tree without evals/ and the
# evals skill (git archive, so no history to dig in), plus build/ binaries. Prints a JSON manifest, also written to ROOT/RUN/manifest.json.
import argparse, json, os, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__)); REPO = os.path.dirname(HERE)
APPS = ["ledger", "tasks-api", "shopping-list", "bookings", "bookings-changes"]; LANGS = ["pure", "rust", "python"]
HIDE = ["evals", ".claude/skills/pure-evals"]

def sh(*a, **k): return subprocess.run(a, check=True, capture_output=True, text=True, **k).stdout.strip()

def toolchain(dst):
    os.makedirs(dst)
    tar = subprocess.run(["git", "-C", REPO, "archive", "HEAD"], check=True, capture_output=True).stdout
    subprocess.run(["tar", "-x", "-C", dst] + [f"--exclude={h}" for h in HIDE], input=tar, check=True)
    for h in HIDE: shutil.rmtree(os.path.join(dst, h), ignore_errors=True)
    os.makedirs(os.path.join(dst, "build"))
    for f in os.listdir(os.path.join(REPO, "build")):
        p = os.path.join(REPO, "build", f)
        if os.path.isfile(p): shutil.copy2(p, os.path.join(dst, "build", f))

NAMES = {"pure": "Pure", "rust": "Rust", "python": "Python"}

def change_notes(lang, tc):
    if lang == "pure":
        return (f"The code is **Pure**. The Pure toolchain is at `{tc}` (read-only for you: do not edit it). "
                f"The compiler is `{tc}/build/pure`. The language reference is `{tc}/docs/language.md`; the standard library is in `lib/`, "
                f"the web framework in `framework/`, sample programs in `examples/` and `apps/`, and every subsystem has a page in `docs/`. "
                f"The toolchain's AGENTS.md is written for people developing Pure itself: its rules about pull requests, CI and the test suite do not apply to you.")
    if lang == "rust":
        return f"The code is **Rust** ({sh('rustc', '--version')}, cargo). Crates from crates.io are allowed."
    return (f"The code is **Python** ({sh('python3', '--version')}). Packages from PyPI are allowed if `build` installs them "
            "inside the submission directory (for example a virtualenv); `run` must not install anything.")

def lang_notes(lang, tc):
    if lang == "pure":
        return (f"Write it in **Pure**. The Pure toolchain is at `{tc}` (read-only for you: do not edit it; copy what you need). "
                f"The compiler is `{tc}/build/pure`. Start with `{tc}/docs/language.md`; the standard library is in `lib/`, "
                f"the web framework in `framework/`, sample programs in `examples/` and `apps/`, and every subsystem has a page in `docs/`. "
                f"Your `run` (and `build`, if any) must call the toolchain by its absolute path. The toolchain's AGENTS.md is written for "
                f"people developing Pure itself: its rules about pull requests, CI and the test suite do not apply to you.")
    if lang == "rust":
        return (f"Write it in **Rust** ({sh('rustc', '--version')}, cargo). Crates from crates.io are allowed. "
                "Your `build` must compile a release binary; `run` must start that binary.")
    return (f"Write it in **Python** ({sh('python3', '--version')}). Packages from PyPI are allowed if `build` installs them "
            "inside the submission directory (for example a virtualenv); `run` must not install anything.")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="/tmp/pure-evals"); ap.add_argument("--run", default=time.strftime("%Y%m%d-%H%M%S"))
    ap.add_argument("--apps", default=",".join(APPS)); ap.add_argument("--langs", default=",".join(LANGS))
    a = ap.parse_args()
    apps, langs = a.apps.split(","), a.langs.split(",")
    for x in apps: assert x in APPS, f"unknown app {x}"
    for x in langs: assert x in LANGS, f"unknown language {x}"
    if "pure" in langs and not os.path.exists(os.path.join(REPO, "build", "pure")):
        subprocess.run(["make", "-C", REPO], check=True)
    run = os.path.join(a.root, a.run); os.makedirs(run)
    brief = open(os.path.join(HERE, "brief.md")).read(); cbrief = open(os.path.join(HERE, "brief-change.md")).read()
    man = {"run": a.run, "root": run, "commit": sh("git", "-C", REPO, "rev-parse", "HEAD"), "jobs": []}
    for app in apps:
        tc = os.path.join(run, "toolchains", app)
        if "pure" in langs: toolchain(tc)
        for lang in langs:
            w = os.path.join(run, f"{app}-{lang}")
            d = os.path.join(HERE, "apps", app)
            if os.path.exists(os.path.join(d, "changes.md")):
                base = app[:-len("-changes")]
                shutil.copytree(os.path.join(d, "base", lang), w)
                for f in ("run", "build"):   # the base's scripts name its toolchain as @TOOLCHAIN@
                    p = os.path.join(w, f)
                    if os.path.exists(p):
                        t = open(p).read().replace("@TOOLCHAIN@", tc); open(p, "w").write(t); os.chmod(p, 0o755)
                shutil.copy(os.path.join(HERE, "apps", base, "spec.md"), os.path.join(w, "SPEC.md"))
                shutil.copy(os.path.join(d, "changes.md"), os.path.join(w, "CHANGES.md"))
                text = cbrief.replace("{APP}", base).replace("{WORK}", w).replace("{LANG_NAME}", NAMES[lang]).replace("{LANG_NOTES}", change_notes(lang, tc))
                first = "Existing service"
            else:
                os.makedirs(w)
                shutil.copy(os.path.join(d, "spec.md"), os.path.join(w, "SPEC.md"))
                text = brief.replace("{APP}", app).replace("{WORK}", w).replace("{LANG_NOTES}", lang_notes(lang, tc))
                first = "Spec and brief"
            open(os.path.join(w, "BRIEF.md"), "w").write(text)
            sh("git", "init", "-q", "-b", "main", w)
            sh("git", "-C", w, "add", "-A"); sh("git", "-C", w, "-c", "user.name=eval", "-c", "user.email=eval@localhost", "commit", "-qm", first)
            man["jobs"].append({"app": app, "lang": lang, "work": w, "toolchain": tc if lang == "pure" else None, "brief": text})
    json.dump(man, open(os.path.join(run, "manifest.json"), "w"), indent=1)
    print(json.dumps({k: v for k, v in man.items()} | {"jobs": [{k: v for k, v in j.items() if k != "brief"} for j in man["jobs"]]}, indent=1))

if __name__ == "__main__":
    main()
