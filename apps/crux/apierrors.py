#!/usr/bin/env python3
"""Writes apps/crux/apierrors.pure: the API's error messages in Crux's 10 languages, from Crux's own translation files
(config/locales/frontend/splash/api_errors/*.yml in d12/crux-app, read-only), so an error says what Rails says
(Api::ApiController#api_error, I18n.t("frontend.splash.api_errors.KEY")).

    python3 apps/crux/apierrors.py [CRUX_APP_DIR]     (default ../crux-app)

One literal per language: "\\nKEY\\tTEXT" lines, looked up by ae.text; a key missing in a language falls back to
English, as I18n's fallback does.  Interpolations stay as Rails writes them (%{id}) and ae.fill replaces them."""
import json, os, re, subprocess, sys

LANGS = ["en", "fr", "nl", "es", "pt", "it", "fi", "cs", "vi", "de"]  # LOCALE_NAME_MAP, English the default
CATALOGS = [("frontend/splash/api_errors_gym", "frontend.splash.api_errors_gym.", "gym."),  # GymApiErrors#gym_error
            ("frontend/app/notifications", "frontend.app.notifications.", "notif."),  # notification descriptions
            ("frontend/splash/api_errors_teams", "frontend.splash.api_errors_teams.", "teams."),  # Teams::ErrorCopy.t
            ("frontend/splash/api_errors_competitions", "frontend.splash.api_errors_competitions.", "comp."),  # Competitions::ErrorCopy.t
            ("frontend/splash/validation_errors", "frontend.splash.validation_errors.", "ve."),  # ActiveModel full_messages: ve.format, ve.models.MODEL.attributes.ATTR, ve.models.MODEL.messages.KEY
            ("frontend/app/teams", "frontend.app.teams.messages.server.", "tmsg."),
            ("frontend/app/teams", "frontend.app.teams.chat.errors.", "tchat.err."), ("frontend/app/teams", "frontend.app.teams.chat.server.", "tchat."),
            ("frontend/app/teams", "frontend.app.teams.medical.notifications.", "tmed."),
            ("frontend/app/teams", "frontend.app.teams.exercises.defaults.", "tex."),
            ("frontend/app/teams", "frontend.app.teams.assignments.notification.", "tan."),
            ("frontend/app/teams", "frontend.app.teams.member_notifications.", "tmn."),
            ("frontend/app/teams", "frontend.app.teams.dues.notifications.", "tdn."),
            ("frontend/app/teams", "frontend.app.teams.slots.notifications.", "tsn."), ("frontend/app/teams", "frontend.app.teams.calendar.weekdays_short.", "tcw."),
            ("frontend/app/teams", "frontend.app.teams.calendar.months_short.", "tcm."), ("frontend/app/teams", "frontend.app.teams.calendar.notifications.date", "tcal.date"), ("frontend/app/teams", "frontend.app.teams.calendar.feed.", "tfeed.")]  # Teams::Messages.t  # Teams::ErrorCopy.t  # notification descriptions  # GymApiErrors#gym_error
EXTRA = [("frontend/app/competitions", "frontend.app.competitions.leaderboard.hidden_climber"), ("frontend/app/teams", "frontend.app.teams.child_profiles.consent.declaration")]  # Teams::MinorPrivacy's "@Hidden climber"
HERE = os.path.dirname(os.path.abspath(__file__))


def load(path):
    """KEY.PATH -> text, flattened; YAML read by Ruby's Psych, which is what Rails' I18n reads it with"""
    js = subprocess.run(["ruby", "-ryaml", "-rjson", "-e", "print JSON.generate(YAML.load_file(ARGV[0]))", path], capture_output=True, text=True, check=True).stdout
    out = {}
    def walk(pre, v):
        if isinstance(v, dict):
            for k, w in v.items():
                walk(pre + [str(k)], w)
        else:
            out[".".join(pre)] = v
    walk([], json.loads(js))
    return out


def lit(s):
    return '"' + "".join(c if (c.isprintable() and c not in '"\\') or ord(c) > 127 else "\\x%02x" % ord(c) for c in s) + '"'


def main():
    crux = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "..", "..", "crux-app")
    base = os.path.join(crux, "config", "locales", "frontend", "splash", "api_errors")
    pre = "frontend.splash.api_errors."
    cats = {}
    for lang in LANGS:
        rows = load(os.path.join(base, f"{lang}.yml"))
        cats[lang] = {k[len(lang) + 1 + len(pre):]: v for k, v in rows.items() if k.startswith(lang + "." + pre)}
    for sub, scope, short in CATALOGS:  # other catalogs of whole scopes, stored as SHORT + key
        for lang in LANGS:
            f = os.path.join(crux, "config", "locales", sub, f"{lang}.yml")
            rows = load(f) if os.path.exists(f) else {}
            pre2 = lang + "." + scope
            for k, v in rows.items():
                if k.startswith(pre2) and isinstance(v, str):
                    cats[lang][short + k[len(pre2):]] = v
    for sub, key in EXTRA:  # other I18n keys the API writes, stored under their full name
        for lang in LANGS:
            f = os.path.join(crux, "config", "locales", sub, f"{lang}.yml")
            v = load(f).get(lang + "." + key) if os.path.exists(f) else None
            if v is not None:
                cats[lang][key] = v
    skip = os.environ.get("CRUX_ROUTES_SKIP")  # other apps' names (never committed): drop any key or text that names one
    if not skip:
        sys.exit("apierrors: set CRUX_ROUTES_SKIP (a regex of names that must not be committed)")
    if skip:
        bad = re.compile(skip, re.I)
        drop = {k for lang in LANGS for k, v in cats[lang].items() if bad.search(k) or bad.search(str(v))}
        for lang in LANGS:
            cats[lang] = {k: v for k, v in cats[lang].items() if k not in drop}
    keys = list(cats["en"])
    lines = ["; load: lib/bytes.pure lib/text.pure",
             "; GENERATED by apps/crux/apierrors.py from Crux's config/locales/frontend/splash/api_errors: do not edit by hand.",
             "; The API's error messages (Api::ApiController#api_error) in Crux's languages: ae.text LANG KEY, ae.fill for %{name}.",
             f'(def ae.langs () bytes "{" ".join(LANGS)}") ; LOCALE_NAME_MAP: what preferred_app_language may name']
    for lang in LANGS:
        body = "".join(f"\n{k}\t{cats[lang].get(k, cats['en'][k])}" for k in keys) + "\n"
        lines.append(f"(def ae.{lang} () bytes {lit(body)})")
    chain = '""'
    for lang in reversed(LANGS):
        chain = f'(if (bytes.eq lang "{lang}") (ae.{lang}) {chain})'
    lines += [f"(def ae.blob ((lang bytes)) bytes {chain})",
              '(def ae.in ((blob bytes) (key bytes)) bytes ; the text of key in one catalog, "" if absent',
              '  (let at (bytes.find blob (bytes.cat3 "\\n" key "\\t")) (if (< at 0) ""',
              '    (let s (+ at (+ (len key) 2)) (let rest (bytes.slice blob s (len blob)) (bytes.slice rest 0 (bytes.find rest "\\n")))))))',
              '(def ae.text ((lang bytes) (key bytes)) bytes ; the message in lang, else English, else the key',
              '  (let t (ae.in (ae.blob lang) key) (if (> (len t) 0) t (let e (ae.in (ae.en) key) (if (> (len e) 0) e key)))))',
              '(def ae.fill ((t bytes) (name bytes) (v bytes)) bytes ; %{name} replaced by v (each occurrence)',
              '  (text.replace t (bytes.cat3 "%{" name "}") v))',
              '(def ae.squish ((s bytes)) bytes ; String#squish: runs of spaces to one, none at the ends',
              '  (let t (bytes.trim s) (for i 0 8 r t (text.replace r "  " " "))))',
              '(test ae-en (bytes.eq (ae.fill (ae.text "en" "not_found.climb") "id" "5") "Could not find climb 5"))',
              '(test ae-fallback (and (bytes.eq (ae.text "xx" "not_found.generic") "Not found") (bytes.eq (ae.text "fr" "no.such.key") "no.such.key")))',
              '(test ae-squish (bytes.eq (ae.squish (ae.fill (ae.text "en" "not_found.gym") "id" "")) "Could not find gym"))', ""]
    out = os.path.join(HERE, "apierrors.pure")
    open(out, "w", encoding="utf-8").write("\n".join(lines))
    print(f"apierrors: {len(keys)} keys in {len(LANGS)} languages to {out}")


if __name__ == "__main__":
    main()
