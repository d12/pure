#!/usr/bin/env python3
"""Writes apps/crux/wasm/strings.pure: the Pure screens' words in Crux's 10 languages, taken from Crux's own
translation files (app/javascript/locales/app/*.json in d12/crux-app), so a screen says what the React app says.

    python3 apps/crux/wasm/strings.py [CRUX_APP_DIR]     (default ../crux-app)

Each screen gets a sum of keys (cl.t, cp.t, gs.t, gp.t) and one catalog function per language that cases over it,
so a key missing from a language does not compile (docs/i18n.md).  Templates use framework/i18n.pure's form:
%1..%9 for Crux's %{name} arguments (in the order given below), | between plural forms, %% and %| for literals.
Crux's <b1>..</b1> markup is dropped: the screen passes each argument as the html it already is.  A key Crux
writes as a 1_x / n_x pair becomes one plural template (its "1" becomes %1).  A key missing in a language falls
back to English, as i18next does."""
import json, os, re, sys

LANGS = ["en", "fr", "pt", "it", "nl", "es", "fi", "cs", "vi", "de"]  # Crux's supportedLngs, English the fallback
# the CLDR categories framework/i18n.pure gives each language, in template order
FORMS = {"en": ["one", "other"], "fr": ["one", "other"], "pt": ["one", "other"], "it": ["one", "other"], "nl": ["one", "other"],
         "es": ["one", "other"], "fi": ["one", "other"], "cs": ["one", "few", "other"], "vi": ["other"], "de": ["one", "other"]}
A = "frontend.app."
# (key, source, argument names): source is a Crux key, ("1n", one-key, n-key), ("cat", key, key) or ("own", {lang: text})
SCREENS = {
  "cl": [
    ("climbs", "gym_show.buttons.climbs", []),
    ("count", "gym_custom_climbs_list.title_climbs", ["total"]),
    ("back", "barcode.back", []),
    ("all-climbs", "gym_custom_climbs_list.sent_status.all", []),
    ("sent", "gym_custom_climbs_list.sent_status.sent", []),
    ("not-sent", "gym_custom_climbs_list.sent_status.not_sent", []),
    ("wall", "teams.climbs.filters.wall", []),
    ("all", "competition_admin.climbs.filter_all", []),
    ("sort", "climb_filter_drawer.sort_by", []),
    ("newest", "gym_custom_climbs_list.sort_options.set_date", []),
    ("by-grade", "gym_custom_climbs_list.sort_options.grade", []),
    ("most-sends", "gym_custom_climbs_list.sort_options.sends", []),
    ("by-name", "gym_custom_climbs_list.sort_options.alphabetical", []),
    ("search", "gym_custom_climbs_list.search_placeholder_short", []),
    ("search-label", "gym_custom_climbs_list.open_search", []),
    ("no-climbs", "gym_custom_climbs_list.no_climbs", []),
    ("clear", "teams.climbs.filters.clear", []),
    ("ungraded", "common.ungraded", []),
    ("untitled", "update_wall_dialog.removed_holds.unnamed", []),
    ("set-by", "new_climb_gallery_row.set_by", ["setter"]),
    ("you-sent", "climb_gallery_tile.sent", []),
    ("sends", ("1n", "gym_show.1_send", "gym_show.n_sends"), ["count"]),
  ],
  "cp": [
    ("set-on", "gym_analytics.climbs.set_on", ["date"]),
    ("sign-in", "start_page.sign_in_button", []),
    ("mark-as-sent", "climb_show.mark_as_sent", []),
    ("log-repeat", "climb_show.log_repeat", []),
    ("undo", "climb_show.menu.undo_recent_send", []),
    ("title", "mark_as_sent_dialog.title", []),
    ("when", "mark_as_sent_dialog.when_did_you_send", []),
    ("attempts", "mark_as_sent_dialog.how_many_attempts_did_it_take", []),
    ("attempts-again", "mark_as_sent_dialog.how_many_attempts_this_time", []),
    ("invalid-date", "mark_as_sent_dialog.invalid_date", []),
    ("failed-send", "mark_as_sent_dialog.errors.failed_to_send", []),
    ("cancel", "climb_show.undo_send_dialog.cancel", []),
    ("submit-mark", "mark_as_sent_dialog.mark_as_sent", []),
    ("submit-repeat", "mark_as_sent_dialog.log_repeat", []),
    ("sends", "climb_show.stats.sends", []),
    ("no-sends", "climber_stats.no_sends_here.title", []),
    ("comments", "notifications_settings.comments_header", []),
    ("no-comments", ("cat", "climb_show.comments_box.no_comments_1", "climb_show.comments_box.no_comments_2"), []),
    ("placeholder", "climb_show.comments_box.placeholder", []),
    ("add-comment", "post_comment_form.add_comment", []),
    ("posting", "post_comment_form.posting", []),
    ("no-content", "post_comment_form.errors.no_content", []),
    ("failed-post", "post_comment_form.errors.failed_to_post", []),
    ("repeat", ("own", {"en": "Repeat", "fr": "Répétition", "pt": "Repetição", "it": "Ripetizione", "nl": "Herhaling", "es": "Repetición",
                        "fi": "Uusinta", "cs": "Opakování", "vi": "Leo lại", "de": "Wiederholung"}), []),
  ],
  "gs": [
    ("find-gym", "not_found.find_gym_button", []),
    ("search", "select_gym.search_label", []),
    ("loading", "create_or_edit_webhook_registration_dialog.loading", []),
    ("failed", "common.generic_error", []),
    ("no-results", "select_gym.no_results", []),
    ("more", "select_gym.search_placeholder", []),
  ],
  "gp": [
    ("follow", "gym_show.buttons.follow", []),
    ("following", "gym_show.buttons.following", []),
    ("sign-in", "start_page.sign_in_button", []),
    ("climbs", "gym_show.buttons.climbs", []),
    ("switch", "gym_show.community.switch_gym", []),
    ("activity", "climb_show.activity", []),
    ("empty", "empty_states.feed.body", []),
    ("failed-follow", "gym_show.messages.failed_to_follow", []),
    ("failed-unfollow", "gym_show.messages.failed_to_unfollow", []),
    ("climbers", ("1n", "gym_show.1_climber", "gym_show.n_climbers"), ["count"]),
    ("sends", ("1n", "gym_show.1_send", "gym_show.n_sends"), ["count"]),
    ("sent", "activity_feed_items.climb_sent.header", ["userName", "climbName"]),
    ("commented", "activity_feed_items.climb_comment_with_text.header", ["userName", "climbName"]),
    ("send-milestone", "activity_feed_items.send_milestone.header", ["climbName", "milestoneCount"]),
    ("like-milestone", "activity_feed_items.like_milestone.header", ["climbName", "milestoneCount"]),
    ("new-climb", "offline_sync.kinds.climb_create.named", ["name"]),
    ("a-climb", "teams.assignments.notes.a_climb", []),
  ],
}

def flat(d, p=""):
    for k, v in d.items():
        q = p + "." + k if p else k
        if isinstance(v, dict): yield from flat(v, q)
        else: yield q, v

def tpl(s, args):
    s = re.sub(r"</?b\d>", "", s).replace("%", "%%").replace("|", "%|")
    def arg(m):
        if m.group(1) not in args: sys.exit(f"unknown argument %{{{m.group(1)}}} in {s!r}")
        return "%" + str(args.index(m.group(1)) + 1)
    return re.sub(r"%%\{(\w+)\}", arg, s)

def text(cat, en, lang, key, args):
    if not isinstance(key, str):
        kind = key[0]
        if kind == "own": return tpl(key[1][lang], args)
        if kind == "cat": return text(cat, en, lang, key[1], args) + " " + text(cat, en, lang, key[2], args)
        one = re.sub(r"(?<!\d)1(?!\d)", "%{count}", raw(cat, en, key[1]), count=1)
        n = text(cat, en, lang, key[2], args)
        return "|".join(tpl(one, args) if f == "one" else n for f in FORMS[lang])
    return tpl(raw(cat, en, key), args)

def raw(cat, en, key):
    v = cat.get(A + key)
    if not isinstance(v, str):
        v = en.get(A + key)
        if not isinstance(v, str): sys.exit(f"no English for {key}")
    return v

def pure(s): return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'

def main():
    crux = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "../../../../crux-app")
    L = os.path.join(crux, "app/javascript/locales/app")
    cats = {lg: dict(flat(json.load(open(os.path.join(L, lg + ".json")))[lg]["translation"])) for lg in LANGS}
    out = ["; load: lib/bytes.pure lib/time.pure lib/tzdata.pure lib/tz.pure framework/http.pure framework/html.pure framework/i18n.pure",
           "; GENERATED by apps/crux/wasm/strings.py from Crux's translation files: do not edit by hand.",
           "; The Pure screens' words in Crux's 10 languages; X.tpl LOC KEY is the template (framework/i18n.pure's form).",
           "(def cw.langs () bytes " + pure(" ".join(LANGS)) + ") ; what the server may pick (i18n.pick), English the default"]
    for p, keys in SCREENS.items():
        out.append(f"(sum {p}.t " + " ".join(f"({k})" for k, _, _ in keys) + ")")
        for lg in LANGS:
            arms = "\n  ".join(f"({k} () {pure(text(cats[lg], cats['en'], lg, src, args))})" for k, src, args in keys)
            out.append(f"(def {p}.t.{lg} ((k {p}.t)) bytes (case {p}.t k\n  {arms}))")
        disp = f"({p}.t.en k)"
        for lg in reversed(LANGS[1:]):
            code = int.from_bytes(lg.encode(), "big")
            disp = f"(if (== loc {code}) ({p}.t.{lg} k) {disp})"
        out.append(f"(def {p}.tpl (loc (k {p}.t)) bytes {disp})")
    out.append("(test cw-strings-well-formed (and (and (i18n.ok (gp.tpl (i18n.code \"cs\") (make gp.t sends)) 1 (i18n.code \"cs\") 1)"
               " (i18n.ok (gp.tpl (i18n.code \"de\") (make gp.t sent)) 2 (i18n.code \"de\") 0))"
               " (and (bytes.eq (cl.tpl 0 (make cl.t climbs)) \"Climbs\") (bytes.eq (cl.tpl (i18n.code \"fr\") (make cl.t climbs)) \"Blocs\"))))")
    here = os.path.dirname(os.path.abspath(__file__))
    open(os.path.join(here, "strings.pure"), "w").write("\n".join(out) + "\n")
    # one language each, for the browser: a module built with strings.LANG.pure carries only that language's words
    # (the server serves X.LANG.wasm); its catalog is the same function as in strings.pure, so it renders the same
    for lg in LANGS:
        one = out[:2] + ["; " + lg + " only: build the browser module for " + lg + " with this file in place of strings.pure.", out[3]]
        for p, keys in SCREENS.items():
            one.append(f"(sum {p}.t " + " ".join(f"({k})" for k, _, _ in keys) + ")")
            arms = "\n  ".join(f"({k} () {pure(text(cats[lg], cats['en'], lg, src, args))})" for k, src, args in keys)
            one.append(f"(def {p}.t.{lg} ((k {p}.t)) bytes (case {p}.t k\n  {arms}))")
            one.append(f"(def {p}.tpl (loc (k {p}.t)) bytes ({p}.t.{lg} k))")
        open(os.path.join(here, "strings." + lg + ".pure"), "w").write("\n".join(one) + "\n")

main()
