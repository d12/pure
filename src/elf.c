/* ------------------------------------------------------------ native executables: static ARM64 Linux ELF, ARM64 macOS Mach-O
 * `pure build FILE FN -o OUT [--target linux|macos]` writes a standalone executable (default: the
 * host's format).  The ELF has no libc, no dynamic loader, no sections; the Mach-O is the macOS
 * counterpart (src/macho.c): the kernel accepts no static executable there, so it names dyld and
 * libSystem but imports nothing and binds nothing, and talks to the kernel by svc #0x80 directly.  It holds the static call closure of FN,
 * compiled exactly as the JIT compiles it (production mode), so the code a
 * test ran is byte-for-byte the code that ships.  Calls still go through the
 * slot table at SLOTS_P: one zero-fill segment there, filled by _start with
 * PC-relative addresses, so no relocations are needed.  _start parses argv
 * as decimal i64s (missing arguments are 0), calls FN, writes the result and
 * a newline to stdout and exits 0.  A third zero-fill segment holds the arena (control page at ARENA,
 * then 1 GB), so functions may allocate; exhaustion hits the same brk trap and the process dies of
 * SIGTRAP. */
#define ELF_BASE 0x400000UL
#define ELF_HDR (64 + 3 * 56)
#define ELF_ARENA (1UL << 30) /* zero-fill, so pages cost nothing until touched */
static void elf_patch_b(Buf *img, int at, int to, int kind) { /* kind 1: imm19 (b.cond/cbz), 2: imm26 (b/bl) */
    u32 w; memcpy(&w, img->p + at, 4); int32_t off = (to - at) / 4;
    w |= kind == 1 ? ((u32)off & 0x7ffff) << 5 : (u32)off & 0x3ffffff; memcpy(img->p + at, &w, 4);
}
static void elf_flush(Buf *img) { bput(img, cb, cpos); cpos = 0; }
static int elf_root;
static int elf_closure(int s, int *order, int n, u8 *seen) {
    if (seen[s]) return n; seen[s] = 1; Def *d = defs[s];
    if (d && d->kind == D_REC) return n;
    if (d && (d->native || d->fix)) die("%s: ELF builds have no primitives in C yet (database, blake3, flat)", sym_name[s]);
    if (!d || d->kind != D_FN) die("%s: not a function", sym_name[s]);
    if (d->rty != T_INT && s == elf_root) die("%s: ELF builds print an int result only", sym_name[s]);
    for (int i = 0; i < d->np && s == elf_root; i++) if (d->pty[i] != T_INT) die("%s: ELF builds take int arguments only", sym_name[s]);
    for (int i = 0; i < d->ncallees; i++) n = elf_closure(d->callees[i], order, n, seen);
    order[n++] = s; return n;
}
enum { T_LINUX, T_MACOS };
#define MACHO_HDR (32 + 624)
static int macho_finish(Buf *img, int entry, const char *path);
static int build_elf(Def *root, const char *path, int *nfn_out, int *code_out, int target) {
    Buf img = { 0 }; int hsize = target == T_MACOS ? MACHO_HDR : ELF_HDR; char hdr[MACHO_HDR] = { 0 }; bput(&img, hdr, hsize);
    ARCH = A64; cpos = 0;
    /* parse: x0 = NUL-terminated decimal string -> x0 (wrapping, like the language) */
    int parse = img.n;
    a_mov(1, 0); a_movimm(0, 0); a_movimm(3, 0);
    ei(0x39400000 | 1 << 5 | 2);                         /* ldrb w2, [x1] */
    ei(0x7100001F | '-' << 10 | 2 << 5);                 /* cmp w2, '-' */
    ei(0x54000000 | 3 << 5 | 1);                         /* b.ne +3 */
    a_movimm(3, 1); ei(0x91000400 | 1 << 5 | 1);         /* x3 = 1; x1++ */
    ei(0x38400400 | 1 << 12 | 1 << 5 | 2);               /* loop: ldrb w2, [x1], #1 */
    ei(0x51000000 | '0' << 10 | 2 << 5 | 2);             /* sub w2, w2, '0' */
    ei(0x7100001F | 9 << 10 | 2 << 5);                   /* cmp w2, 9 */
    ei(0x54000000 | 4 << 5 | 8);                         /* b.hi done */
    a_movimm(4, 10); ei(0x9B000000 | 4 << 16 | 2 << 10 | 0 << 5 | 0); /* x0 = x0*10 + x2 */
    ei(0x14000000 | (u32)(-6 & 0x3ffffff));              /* b loop */
    ei(0xB4000000 | 2 << 5 | 3);                         /* done: cbz x3, +2 */
    ei(0xCB0003E0);                                      /* neg x0, x0 */
    ei(0xD65F03C0);
    elf_flush(&img);
    /* print: x0 -> stdout as signed decimal + '\n' */
    int print = img.n;
    ei(0xD10003FF | 32 << 10); ei(0x91000000 | 32 << 10 | 31 << 5 | 2);  /* sub sp, 32; x2 = sp + 32 */
    a_movimm(3, '\n'); ei(0x38000C00 | 0x1ff << 12 | 2 << 5 | 3);         /* strb w3, [x2, #-1]! */
    a_mov(4, 0); ei(0xF100001F); ei(0xDA800400 | 0 << 16 | 10 << 12 | 0 << 5 | 5); /* x5 = |x0| (cneg); MIN is 2^63 unsigned */
    a_movimm(6, 10);
    ei(0x9AC00800 | 6 << 16 | 5 << 5 | 7);               /* loop: udiv x7, x5, x6 */
    ei(0x9B008000 | 6 << 16 | 5 << 10 | 7 << 5 | 8);     /* x8 = x5 - x7*10 */
    ei(0x11000000 | '0' << 10 | 8 << 5 | 8);
    ei(0x38000C00 | 0x1ff << 12 | 2 << 5 | 8);
    a_mov(5, 7); ei(0xB5000000 | (u32)(-5 & 0x7ffff) << 5 | 5); /* cbnz x5, loop */
    ei(0xF100001F | 4 << 5); ei(0x54000000 | 3 << 5 | 10); /* cmp x4, 0; b.ge +3 */
    a_movimm(8, '-'); ei(0x38000C00 | 0x1ff << 12 | 2 << 5 | 8);
    a_movimm(0, 1); a_mov(1, 2); ei(0x91000000 | 32 << 10 | 31 << 5 | 3); ei(0xCB000000 | 1 << 16 | 3 << 5 | 2);
    if (target == T_MACOS) { a_movimm(16, 4); ei(0xD4001001); } /* write(1, x1, x2): BSD numbering, svc #0x80 */
    else { a_movimm(8, 64); ei(0xD4000001); }
    ei(0x910003FF | 32 << 10); ei(0xD65F03C0);
    elf_flush(&img);
    /* the program: FN's static call closure, callees first */
    u8 *seen = xcalloc(nsym, 1); int *order = xmalloc(nsym * sizeof(int)), *at = xcalloc(nsym, sizeof(int));
    elf_root = root->sym; int nfn = elf_closure(root->sym, order, 0, seen), maxsym = 0, code = 0;
    for (int i = 0; i < nfn; i++) { int len = codegen(defs[order[i]], A64, 0); at[order[i]] = img.n; bput(&img, cb, len); code += len; if (order[i] > maxsym) maxsym = order[i]; }
    cpos = 0;
    /* _start: fill slots, parse argv, call, print, exit */
    int entry = img.n;
    if (target == T_MACOS) { /* main(argc, argv) called by dyld: keep the callee-saved registers, map the slots and arena */
        ei(0xA9800000 | (u32)(-14 & 0x7f) << 15 | 30 << 10 | 31 << 5 | 29); ei(0x910003FD); /* stp x29, x30, [sp, #-112]!; mov x29, sp */
        for (int r = 19; r < 29; r += 2) ei(0xA9000000 | (u32)((r - 17) & 0x7f) << 15 | (r + 1) << 10 | 31 << 5 | r); /* stp x19..x28; [sp, #96] is scratch */
        a_mov(19, 0); a_mov(20, 1);
        u64 maps[2][2] = { { SLOTS_P, 8ULL * nsym }, { ARENA, 4096 + ELF_ARENA } };
        for (int m = 0; m < 2; m++) { /* mach_vm_allocate(mach_task_self(), &addr, len, VM_FLAGS_FIXED) by Mach trap: exactly there or fail, never replace; brk on failure */
            a_movimm(16, -28); ei(0xD4001001);                                   /* x0 = mach_task_self_trap() */
            a_movimm(1, maps[m][0]); ei(0xF9000000 | 12 << 10 | 31 << 5 | 1); ei(0x910183E1); /* [sp, #96] = addr; x1 = sp + 96 */
            a_movimm(2, (maps[m][1] + 0x3fff) & ~0x3fffULL); a_movimm(3, 0);
            a_movimm(16, -10); ei(0xD4001001); ei(0x34000040); ei(0xD4200020); } /* _kernelrpc_mach_vm_allocate_trap; cbz w0, +2; brk */
    } else { ei(0xF9400000 | 31 << 5 | 19); ei(0x91000000 | 8 << 10 | 31 << 5 | 20); } /* x19 = argc; x20 = argv */
    a_movimm(1, ARENA); a_movimm(0, ARENA + 4096); ei(0xF9000000 | 1 << 5 | 0);          /* arena: bump pointer after the control page */
    a_movimm(0, ARENA + 4096 + ELF_ARENA); ei(0xF9000000 | 1 << 10 | 1 << 5 | 0);       /* and its limit */
    for (int i = 0; i < nfn; i++) {
        int s = order[i], here = img.n + cpos, off = at[s] - here; if (off < -(1 << 20)) die("program too large for adr");
        ei(0x10000000 | ((u32)off & 3) << 29 | (((u32)off >> 2) & 0x7ffff) << 5 | 0); /* adr x0, fn */
        a_movimm(1, SLOTS_P + 8ULL * s); ei(0xF9000000 | 1 << 5 | 0);                 /* str x0, [slot] */
    }
    elf_flush(&img);
    int skips[6];
    for (int i = 0; i < root->np; i++) {
        a_movimm(0, 0); ei(0xF100001F | (u32)(i + 1) << 10 | 19 << 5);   /* cmp argc, i+1 */
        skips[i] = img.n + cpos; ei(0x54000000 | 13);                     /* b.le skip */
        ei(0xF9400000 | (u32)(i + 1) << 10 | 20 << 5 | 0);              /* x0 = argv[i+1] */
        int bl = img.n + cpos; ei(0x94000000); elf_flush(&img); elf_patch_b(&img, bl, parse, 2);
        elf_patch_b(&img, skips[i], img.n, 1);
        a_mov(21 + i, 0);
    }
    for (int i = 0; i < root->np; i++) a_mov(i, 21 + i);
    int callfn = img.n + cpos; ei(0x94000000);
    int callpr = img.n + cpos; ei(0x94000000);
    if (target == T_MACOS) { a_movimm(0, 0); /* return 0 to dyld, which exits */
        for (int r = 19; r < 29; r += 2) ei(0xA9400000 | (u32)((r - 17) & 0x7f) << 15 | (r + 1) << 10 | 31 << 5 | r);
        ei(0xA8C00000 | 14 << 15 | 30 << 10 | 31 << 5 | 29); ei(0xD65F03C0); } /* ldp x29, x30, [sp], #112; ret */
    else { a_movimm(0, 0); a_movimm(8, 93); ei(0xD4000001); }                     /* exit(0) */
    elf_flush(&img); elf_patch_b(&img, callfn, at[root->sym], 2); elf_patch_b(&img, callpr, print, 2);
    if (target == T_MACOS) { int n = macho_finish(&img, entry, path); *nfn_out = nfn; *code_out = code; free(img.p); free(seen); free(order); free(at); return n; }
    /* headers: one R+X segment for the whole file, zero-fill RW segments for the slots and the arena */
    u8 *h = (u8 *)img.p; u64 v;
    memcpy(h, "\x7f" "ELF\2\1\1", 7);
#define W16(o, x) do { u16 t_ = (x); memcpy(h + (o), &t_, 2); } while (0)
#define W32(o, x) do { u32 t_ = (x); memcpy(h + (o), &t_, 4); } while (0)
#define W64(o, x) do { u64 t_ = (x); memcpy(h + (o), &t_, 8); } while (0)
    W16(16, 2); W16(18, 183); W32(20, 1); W64(24, ELF_BASE + entry); W64(32, 64); W16(52, 64); W16(54, 56); W16(56, 3);
    v = 64;  W32(v, 1); W32(v + 4, 5); W64(v + 16, ELF_BASE); W64(v + 24, ELF_BASE); W64(v + 32, img.n); W64(v + 40, img.n); W64(v + 48, 0x10000);
    v = 120; W32(v, 1); W32(v + 4, 6); W64(v + 16, SLOTS_P); W64(v + 24, SLOTS_P); W64(v + 40, 8ULL * (maxsym + 1)); W64(v + 48, 0x10000);
    v = 176; W32(v, 1); W32(v + 4, 6); W64(v + 16, ARENA); W64(v + 24, ARENA); W64(v + 40, 4096 + ELF_ARENA); W64(v + 48, 0x10000); /* arena control page + arena */
#undef W16
#undef W32
#undef W64
    FILE *f = fopen(path, "wb"); if (!f) die("cannot write %s", path);
    fwrite(img.p, 1, img.n, f); fclose(f); chmod(path, 0755);
    *nfn_out = nfn; *code_out = code; int n = img.n; free(img.p); free(seen); free(order); free(at); return n;
}
