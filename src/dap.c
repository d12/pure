/* ------------------------------------------------------------ pure dap: the stepping view (docs/tooling.md)
 * The Debug Adapter Protocol over stdio, on top of pure debug (src/debug.c).  A launch walks the whole run first
 * (an expression, a test or a recorded input) and keeps every step with the frames then live and their bindings;
 * the editor then moves through that list.  Because every step is a value already computed, stepping backwards is
 * as cheap and as exact as stepping forwards: step back, reverse continue and breakpoints in either direction.
 * Evaluate compiles the expression inside the selected frame (its bindings are definitions that return their
 * values), so it answers from the same machine code as the run. */
static int dap_seq = 1, dap_cur, dap_nbp; static char **dap_bpp; static int *dap_bpl;
static void dap_msg(Buf *b) { lsp_send(b); free(b->p); }
static void dap_resp(J *rq, int ok, const char *body, const char *msg) { Buf b = { 0 };
    bprintf(&b, "{\"seq\":%d,\"type\":\"response\",\"request_seq\":%d,\"success\":%s,\"command\":", dap_seq++, jint(jget(rq, "seq"), 0), ok ? "true" : "false"); jescs(&b, jstr(jget(rq, "command")) ? jstr(jget(rq, "command")) : "");
    if (msg) { bprintf(&b, ",\"message\":"); jescs(&b, msg); } bprintf(&b, ",\"body\":%s}", body ? body : "{}"); dap_msg(&b); }
static void dap_event(const char *ev, const char *body) { Buf b = { 0 }; bprintf(&b, "{\"seq\":%d,\"type\":\"event\",\"event\":\"%s\",\"body\":%s}", dap_seq++, ev, body ? body : "{}"); dap_msg(&b); }
static void dap_stop(const char *why) { char b[200]; snprintf(b, sizeof b, "{\"reason\":\"%s\",\"threadId\":1,\"allThreadsStopped\":true}", why); dap_event("stopped", b);
    if (dap_cur < ndsteps) { Buf o = { 0 }; bprintf(&o, "{\"category\":\"console\",\"output\":"); Buf t = { 0 }; bprintf(&t, "[%d/%d] %s\n", dap_cur + 1, ndsteps, dsteps[dap_cur].text); jesc(&o, t.p, t.n); bput(&o, "}", 1); dap_event("output", o.p); free(o.p); free(t.p); } }
static int dap_bp(int i) { DStep *s = &dsteps[i]; if (!s->nfr || !s->fr[0].path) return 0; for (int k = 0; k < dap_nbp; k++) if (dap_bpl[k] == s->fr[0].line && !strcmp(dap_bpp[k], s->fr[0].path)) return 1; return 0; }
static int dap_launch(J *a, char *err, size_t en) {
    const char *prog = jstr(jget(a, "program")), *expr = jstr(jget(a, "expr")), *test = jstr(jget(a, "test")), *rep = jstr(jget(a, "replay")), *db = jstr(jget(a, "db")), *cwd = jstr(jget(a, "cwd"));
    if (!prog) { snprintf(err, en, "launch needs \"program\": the .pure file (its ; load: line names the rest)"); return 0; }
    if (!!expr + !!test + !!rep != 1) { snprintf(err, en, "launch needs one of \"expr\", \"test\" or \"replay\""); return 0; }
    if (cwd && chdir(cwd)) {} if (!getcwd(lsp_root, sizeof lsp_root)) strcpy(lsp_root, ".");
    dbg_depth = jint(jget(a, "depth"), 6); dbg_loops = jint(jget(a, "loops"), 5); dbg_max = jint(jget(a, "maxSteps"), 20000);
    char ap[4096]; if (!realpath(prog, ap)) { snprintf(err, en, "cannot open %s", prog); return 0; }
    FA *f = fa_get(ap, 1); if (!fa_load(f)) { snprintf(err, en, "cannot read %s", ap); return 0; } char **files; int nf = doc_files(f, &files);
    pack_open(); sym_init(); runtime_init(); db_init(); jmp_buf j; die_jmp = &j;
    if (setjmp(j)) { snprintf(err, en, "%s", die_msg); return 0; }
    load_files(files, nf); double tc; compile_all(1, &tc); arena_reset(); dbg_dap = 1;
    if (test) { int s = intern(test, strlen(test)); if (!defs[s] || defs[s]->kind != D_TEST || !test_src || !test_src[s]) { snprintf(err, en, "no test %s", test); die_jmp = 0; return 0; } dbg_run_test(s); }
    else if (rep) dbg_run(dbg_replay_expr(rep, db)); else dbg_run(expr);
    die_jmp = 0; if (!ndsteps) { snprintf(err, en, "nothing to step through"); return 0; } return 1;
}
static void dap_stack(J *rq) { Buf b = { 0 }; bprintf(&b, "{\"stackFrames\":["); DStep *s = &dsteps[dap_cur];
    for (int i = 0; i < s->nfr; i++) { DStepFr *f = &s->fr[i]; if (i) bput(&b, ",", 1); bprintf(&b, "{\"id\":%d,\"name\":", i + 1); jescs(&b, i ? f->name : s->text); bprintf(&b, ",\"line\":%d,\"column\":1", f->line);
        if (f->path) { const char *nm = strrchr(f->path, '/'); bprintf(&b, ",\"source\":{\"name\":"); jescs(&b, nm ? nm + 1 : f->path); bprintf(&b, ",\"path\":"); jescs(&b, f->path); bput(&b, "}", 1); } bput(&b, "}", 1); }
    bprintf(&b, "],\"totalFrames\":%d}", s->nfr); dap_resp(rq, 1, b.p, 0); free(b.p); }
static void dap_vars(J *rq, int ref) { Buf b = { 0 }; bprintf(&b, "{\"variables\":["); DStep *s = &dsteps[dap_cur]; int n = 0;
    if (ref == 1) { bprintf(&b, "{\"name\":\"(step)\",\"value\":"); jescs(&b, s->text); bprintf(&b, ",\"variablesReference\":0}"); n++; }
    if (ref >= 1 && ref <= s->nfr) { DStepFr *f = &s->fr[ref - 1]; for (int k = f->nv - 1; k >= 0; k--) { int shadow = 0; for (int q = k + 1; q < f->nv; q++) shadow |= !strcmp(f->vn[q], f->vn[k]); if (shadow) continue;
            if (n++) bput(&b, ",", 1); bprintf(&b, "{\"name\":"); jescs(&b, f->vn[k]); bprintf(&b, ",\"value\":"); jescs(&b, f->vv[k] ? f->vv[k] : "?"); bprintf(&b, ",\"variablesReference\":0}"); } }
    bput(&b, "]}", 2); dap_resp(rq, 1, b.p, 0); free(b.p); }
static void dap_eval(J *rq, J *a) { const char *x = jstr(jget(a, "expression")); int fi = jint(jget(a, "frameId"), 1); DStep *s = &dsteps[dap_cur]; if (!x) { dap_resp(rq, 0, 0, "no expression"); return; }
    if (fi < 1 || fi > s->nfr) fi = 1; DStepFr *f = &s->fr[fi - 1]; Frame g = { { 0 }, 0 }; bput(&g.pre, "", 0);
    for (int k = 0; k < f->nv; k++) { bprintf(&g.pre, "(let %s (%s) ", f->vn[k], f->vc[k]); g.closes++; }
    char *xs = strdup(x); size_t xn = strlen(x); /* in a module's file, .x means P.x here too */
    for (int i = 0; f->path && ld_mod && i < ld_n; i++) if (ld_mod[i] && !strcmp(ld_paths[i], f->path)) { Buf mb = { 0 }; bprintf(&mb, "(module %.*s) %s", (int)strlen(ld_mod[i]) - 1, ld_mod[i], x); free(xs); xn = mb.n; char *mm; xs = mod_rewrite(mb.p, &xn, &mm); free(mm); break; }
    WN w = { xs, (int)xn, 0, -1, 0, 0 }; i64 v; int ty;
    if (!dbg_eval_in(&g, &w, &v, &ty)) { char m[600]; snprintf(m, sizeof m, "cannot evaluate here: %s", die_msg); dap_resp(rq, 0, 0, m); free(g.pre.p); free(xs); return; }
    char *vs = dbg_val(v, ty); Buf b = { 0 }; bprintf(&b, "{\"result\":"); jescs(&b, vs); bprintf(&b, ",\"variablesReference\":0}"); dap_resp(rq, 1, b.p, 0); free(b.p); free(vs); free(g.pre.p); free(xs); }
static int dap_main(void) {
    signal(SIGPIPE, SIG_IGN); int launched = 0;
    for (;;) { J *m;
        while ((m = lsp_read())) { const char *c = jstr(jget(m, "command")); J *a = jget(m, "arguments"); if (!c) { jfree(m); continue; }
            int d = launched && ndsteps ? dsteps[dap_cur].nfr : 0, i;
            if (!strcmp(c, "initialize")) { dap_resp(m, 1, "{\"supportsConfigurationDoneRequest\":true,\"supportsStepBack\":true,\"supportsTerminateRequest\":true,\"supportsEvaluateForHovers\":true}", 0); dap_event("initialized", 0); }
            else if (!strcmp(c, "launch")) { char err[700] = ""; launched = dap_launch(a, err, sizeof err); if (launched) dap_resp(m, 1, 0, 0); else { dap_resp(m, 0, 0, err); dap_event("terminated", 0); } }
            else if (!strcmp(c, "setBreakpoints")) { const char *p = jstr(jpath(a, "source.path")); char ap[4096]; if (p && !realpath(p, ap)) snprintf(ap, sizeof ap, "%s", p);
                int k = 0; for (i = 0; i < dap_nbp; i++) if (!p || strcmp(dap_bpp[i], ap)) { dap_bpp[k] = dap_bpp[i]; dap_bpl[k++] = dap_bpl[i]; } dap_nbp = k;
                J *bs = jget(a, "breakpoints"); Buf b = { 0 }; bprintf(&b, "{\"breakpoints\":[");
                for (i = 0; bs && bs->t == 4 && i < bs->n; i++) { int l = jint(jget(bs->kid[i], "line"), 0); dap_bpp = realloc(dap_bpp, (dap_nbp + 1) * sizeof *dap_bpp); dap_bpl = realloc(dap_bpl, (dap_nbp + 1) * sizeof *dap_bpl); dap_bpp[dap_nbp] = strdup(ap); dap_bpl[dap_nbp++] = l;
                    int ok = !launched; for (int q = 0; q < ndsteps && !ok; q++) ok = dsteps[q].nfr && dsteps[q].fr[0].path && dsteps[q].fr[0].line == l && !strcmp(dsteps[q].fr[0].path, ap); /* a line no step reaches stays grey */
                    bprintf(&b, "%s{\"verified\":%s,\"line\":%d}", i ? "," : "", ok ? "true" : "false", l); }
                bput(&b, "]}", 2); dap_resp(m, 1, b.p, 0); free(b.p); }
            else if (!strcmp(c, "configurationDone")) { dap_resp(m, 1, 0, 0); if (launched) { int stop = jint(jget(a, "stopOnEntry"), 1); (void)stop; dap_cur = 0; dap_stop("entry"); } }
            else if (!strcmp(c, "threads")) dap_resp(m, 1, "{\"threads\":[{\"id\":1,\"name\":\"replay\"}]}", 0);
            else if (!launched) dap_resp(m, 0, 0, "not launched");
            else if (!strcmp(c, "stackTrace")) dap_stack(m);
            else if (!strcmp(c, "scopes")) { int f = jint(jget(a, "frameId"), 1); char b[160]; snprintf(b, sizeof b, "{\"scopes\":[{\"name\":\"Bindings\",\"variablesReference\":%d,\"expensive\":false}]}", f); dap_resp(m, 1, b, 0); }
            else if (!strcmp(c, "variables")) dap_vars(m, jint(jget(a, "variablesReference"), 0));
            else if (!strcmp(c, "evaluate")) dap_eval(m, a);
            else if (!strcmp(c, "next") || !strcmp(c, "stepIn") || !strcmp(c, "stepOut")) { dap_resp(m, 1, 0, 0); int in = c[4] == 'I', out = c[4] == 'O';
                for (i = dap_cur + 1; i < ndsteps; i++) if (in || (out ? dsteps[i].nfr < d : dsteps[i].nfr <= d)) break;
                if (i >= ndsteps && !out && dap_cur + 1 < ndsteps) i = dap_cur + 1; /* nothing left at this depth (the entry line): step over means step in */
                dap_cur = i < ndsteps ? i : ndsteps - 1; dap_stop("step"); }
            else if (!strcmp(c, "stepBack")) { dap_resp(m, 1, 0, 0); for (i = dap_cur - 1; i > 0; i--) if (dsteps[i].nfr <= d) break; dap_cur = i < 0 ? 0 : i; dap_stop("step"); }
            else if (!strcmp(c, "continue")) { for (i = dap_cur + 1; i < ndsteps && !dap_bp(i); i++); dap_resp(m, 1, "{\"allThreadsContinued\":true}", 0);
                if (i < ndsteps) { dap_cur = i; dap_stop("breakpoint"); } else { dap_event("terminated", 0); } }
            else if (!strcmp(c, "reverseContinue")) { dap_resp(m, 1, 0, 0); for (i = dap_cur - 1; i > 0 && !dap_bp(i); i--); dap_cur = i < 0 ? 0 : i; dap_stop(i > 0 ? "breakpoint" : "entry"); }
            else if (!strcmp(c, "pause")) { dap_resp(m, 1, 0, 0); dap_stop("pause"); }
            else if (!strcmp(c, "disconnect") || !strcmp(c, "terminate")) { dap_resp(m, 1, 0, 0); if (c[0] == 't') dap_event("terminated", 0); jfree(m); return 0; }
            else dap_resp(m, 0, 0, "not supported");
            jfree(m); }
        char t[65536]; ssize_t r = read(0, t, sizeof t); if (r <= 0) return 0; bput(&lsp_in, t, r); }
}
