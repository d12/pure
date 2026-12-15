#!/usr/bin/env python3
"""Writes apps/crux/ROUTES.md: every route of Crux's config/routes.rb (read-only) and whether the Pure port answers it.

  python3 apps/crux/routes.py [../crux-app/config/routes.rb]

A route is "ported" when the app (crux.pure, social.pure, notices.pure, lists.pure, leaders.pure, setting.pure, walls.pure, staff.pure, account.pure, publicapi.pure) matches its method and path with route.get / route.post / route.is
(parameter names may differ), and "shell" when it is a GET under /app/ that the SPA shell answers through the
/app/* fallback (the React app works out the screen from the URL; app#* actions that also set SEO tags or redirect
are marked in NOTES).  Everything else is "todo".  The parse follows scopes, namespaces and module blocks by their
do/end nesting; it is a checklist, not a router.
"""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "..", "..", "crux-app", "config", "routes.rb")

# Notes on routes the port answers differently or only in part.
NOTES = {
    "GET /api/gyms/:gym_slug/custom_climbs_paginated": "set-date order and type/active filters; other sorts and filters (grade, wall, tags, sent, name, list, photo) not yet",
    "GET /api/gym_by_slug/:gym_slug": "no plan, entitlements, foot rules, climber count or trial checklist yet",
    "GET /api/gyms/:id": "as gym_by_slug",
    "GET /api/climbs/:id": "no beta-video flag, LED state, angle grades, focus points or renderer URLs yet",
    "POST /api/send_climb/:id": "no leaderboard points, activity feed, webhooks or push yet",
    "GET /api/notifications": "an empty list until notifications are ported",
    "GET /api/search_gym_by_name": "an empty query lists gyms by id (recently visited gyms first is not ported)",
    "GET /login": "the SPA shell; no SignInContext props yet",
    "GET /login/google": "a 303 to Google, not OmniAuth's auto-submitting form (no POST needed: the state cookie protects it)",
    "GET /app": "guests to /login, others to their gym",
    "POST /users/auth/google_oauth2/callback": "ID token by form_post (framework/oidc.pure); OmniAuth's code flow is not needed",
    "POST /users/auth/apple/callback": "ID token by form_post; the code exchange for account deletion's revoke is not ported yet",
}

OTHER = re.compile(os.environ.get("CRUX_ROUTES_SKIP", r"_vs_|-vs-"), re.I)


def parse(path):
    stack, out = [], []
    for raw in open(path):
        line = raw.split("#", 1)[0].rstrip() if not re.search(r'"[^"]*#', raw) else raw.rstrip()
        s = line.strip()
        if not s:
            continue
        m = re.match(r'(namespace|scope)\b(.*?)\s+do\s*(\|.*\|)?$', s)
        if m:
            kind, args = m.group(1), m.group(2)
            prefix = ""
            if kind == "namespace":
                n = re.search(r':(\w+)', args)
                prefix = "/" + n.group(1) if n else ""
            else:
                p = re.search(r'path:\s*["\']([^"\']+)', args) or re.match(r'\s*["\']([^"\']+)', args)
                prefix = p.group(1) if p else ""
            stack.append(prefix)
            continue
        if re.search(r'\bdo\s*(\|[^|]*\|)?$', s):
            stack.append("")
            continue
        if s == "end":
            if stack:
                stack.pop()
            continue
        m = re.match(r'(get|post|put|patch|delete|match)\s+["\']([^"\']*)["\'](.*)$', s)
        if not m:
            if s.startswith("devise_for"):
                out.append(("POST", "/users/auth/google_oauth2/callback", "users/omniauth_callbacks#google_oauth2"))
                out.append(("POST", "/users/auth/apple/callback", "users/omniauth_callbacks#apple"))
            if s.startswith("ActiveAdmin.routes"):
                out.append(("*", "/site_admin/*", "ActiveAdmin"))
            continue
        verb, p, rest = m.groups()
        if verb == "match":
            v = re.search(r'via:\s*:?(\w+)', rest)
            verb = v.group(1) if v else "all"
        to = re.search(r'to:\s*["\']([^"\']+)', rest)
        target = to.group(1) if to else ("redirect" if "redirect" in rest else "")
        prefix = "".join(stack)
        full = (prefix.rstrip("/") + ("/" + p.lstrip("/") if p not in ("", "/") else "")) or "/"
        if not full.startswith("/"):
            full = "/" + full
        out.append((verb.upper(), full, target))
    return out

def norm(p):
    p = re.sub(r'\([^)]*\)', '', p)  # optional segments: the required form
    p = re.sub(r':\w+', ':', p)
    p = re.sub(r'\*\w+', '*', p)
    return p.rstrip("/") or "/"

APP_FILES = ["crux.pure", "social.pure", "notices.pure", "lists.pure", "leaders.pure", "setting.pure", "walls.pure", "staff.pure", "account.pure", "teams.pure", "messages.pure", "chat.pure", "medical.pure", "assign.pure", "asgw.pure", "asgt.pure", "asgx.pure", "asgs.pure", "asgk.pure", "asgv.pure", "reports.pure", "scans.pure", "roster.pure", "comps.pure", "compsc.pure", "compsa.pure", "compsu.pure", "compsk.pure", "compse.pure", "dues.pure", "duesw.pure", "duesc.pure", "duesf.pure", "duesf2.pure", "events.pure", "eventw.pure", "eventsl.pure", "feed.pure", "athlete.pure", "teamset.pure", "duesk.pure", "exportl.pure", "mcomp.pure", "announce.pure", "invite.pure", "resource.pure", "teamadm.pure", "teamclimb.pure", "publicapi.pure"]  # the app's files (schema, shapes, demo and tests match no routes)

def ported():
    src = "".join(open(os.path.join(HERE, f)).read() for f in APP_FILES)
    got = set()
    for m in re.finditer(r'\(route\.(get|post) (?:q|\(\. cx q x\)) "([^"]+)"\)', src):
        got.add((m.group(1).upper(), norm(m.group(2))))
    for m in re.finditer(r'\(route\.is (?:q|\(\. cx q x\)) "(\w+)" "([^"]+)"\)', src):
        got.add((m.group(1).upper(), norm(m.group(2))))
    return got

def main():
    # Routes about other companies' apps (marketing pages, switch offers, imports) stay out of this public file.
    routes = [r for r in parse(SRC) if not OTHER.search(r[1] + " " + r[2])]
    got = ported()
    rows, counts = [], {"ported": 0, "shell": 0, "todo": 0}
    for verb, path, target in routes:
        key = (verb, norm(path))
        if key in got:
            st = "ported"
        elif verb == "GET" and target.startswith("app#") and norm(path).startswith("/app/"):
            st = "shell"
        else:
            st = "todo"
        counts[st] += 1
        note = NOTES.get(f"{verb} {path}", "")
        rows.append(f"| {'✅' if st == 'ported' else ('🟡' if st == 'shell' else '⬜')} {st} | `{verb}` | `{path}` | {target} | {note} |")
    with open(os.path.join(HERE, "ROUTES.md"), "w") as f:
        f.write("# Crux routes on Pure\n\n")
        f.write("Generated by `python3 apps/crux/routes.py` from Crux's `config/routes.rb` and the routes `apps/crux/crux.pure` matches: do not edit by hand.\n\n")
        f.write(f"{len(routes)} routes (routes about other companies' apps left out): **{counts['ported']} ported**, {counts['shell']} answered by the SPA shell, {counts['todo']} to do.\n\n")
        f.write("- **ported**: `crux.pure` answers it (see the note for what is not there yet).\n")
        f.write("- **shell**: a page of the React app; the shell answers it with the boot props, and the screen works once its API calls are ported. The app#* actions' SEO tags and redirects are not ported yet.\n")
        f.write("- **todo**: not answered yet (404).\n\n")
        f.write("| Status | Method | Path | Rails | Note |\n|---|---|---|---|---|\n")
        f.write("\n".join(rows) + "\n")
    print(f"routes: {len(routes)} ({counts})")

if __name__ == "__main__":
    main()
