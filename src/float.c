/* ------------------------------------------------------------ deterministic elementary functions for float (docs/float.md)
 * libm's sin, exp, log and pow differ between glibc, macOS and musl in the last bit, so a program (or a test, or a
 * proof's counterexample replay) could print different results on the M2 and on Graviton.  These are written only
 * with IEEE + - * / and exact operations (ldexp, frexp, floor, the comparisons), never contracted into fma, so
 * every machine computes the same bits.  The algorithms and coefficients are fdlibm's (Sun, freely redistributable;
 * the same ones musl uses): within 1 ulp of the true result for exp, log, sin, cos and atan; tan and atan2 are built
 * from them and stay within a few ulps; pow is exact for small integer exponents and within a few ulps otherwise
 *, log x and y log x carried in double-double.  Trigonometric reduction: two-part Cody-Waite below 2^20, Payne-Hanek with
 * 192 bits of 2/pi above, so sin and cos stay within 1 ulp up to 1e308.  Measured against glibc on 2M random inputs per
 * range and checked bit-identical on x86-64 (gcc, clang) and ARM64 (qemu): docs/float.md. */
#if defined(__clang__)
#pragma clang fp contract(off)
#else
#pragma GCC optimize("fp-contract=off")
#endif
/* no <math.h>: its fadd/fmul/fsub collide with the code generator's names; these builtins are exact operations */
#define fabs __builtin_fabs
#define floor __builtin_floor
#define ceil __builtin_ceil
#define trunc __builtin_trunc
#define round __builtin_round
#define sqrt __builtin_sqrt
#define ldexp __builtin_ldexp
#define frexp __builtin_frexp
#define fmod __builtin_fmod
#define signbit __builtin_signbit
static double fm_exp(double x) {
    static const double ln2hi = 6.93147180369123816490e-01, ln2lo = 1.90821492927058770002e-10, invln2 = 1.44269504088896338700e+00,
        P1 = 1.66666666666666019037e-01, P2 = -2.77777777770155933842e-03, P3 = 6.61375632143793436117e-05, P4 = -1.65339022054652515390e-06, P5 = 4.13813679705723846039e-08;
    if (x != x) return x; if (x > 7.09782712893383973096e+02) return 1.0 / 0.0; if (x < -7.45133219101941108420e+02) return 0.0;
    if (fabs(x) < 0x1p-28) return 1.0 + x;
    double kd = floor(x * invln2 + 0.5); int k = (int)kd; double hi = x - kd * ln2hi, lo = kd * ln2lo, r = hi - lo, t = r * r;
    double c = r - t * (P1 + t * (P2 + t * (P3 + t * (P4 + t * P5))));
    double y = 1.0 - ((lo - (r * c) / (2.0 - c)) - hi);
    return ldexp(y, k);
}
static double fm_log(double x) {
    static const double ln2hi = 6.93147180369123816490e-01, ln2lo = 1.90821492927058770002e-10,
        Lg1 = 6.666666666666735130e-01, Lg2 = 3.999999999940941908e-01, Lg3 = 2.857142874366239149e-01, Lg4 = 2.222219843214978396e-01,
        Lg5 = 1.818357216161805012e-01, Lg6 = 1.531383769920937332e-01, Lg7 = 1.479819860511658591e-01;
    if (x != x || x == 1.0 / 0.0) return x; if (x < 0) return 0.0 / 0.0; if (x == 0) return -1.0 / 0.0;
    int e; double m = frexp(x, &e); /* x = m 2^e, m in [0.5, 1) */
    if (m < 0.70710678118654752440) { m *= 2; e--; } /* m in [sqrt(2)/2, sqrt(2)) */
    double f = m - 1.0, k = e, hfsq = 0.5 * f * f, s = f / (2.0 + f), z = s * s, w = z * z;
    double t1 = w * (Lg2 + w * (Lg4 + w * Lg6)), t2 = z * (Lg1 + w * (Lg3 + w * (Lg5 + w * Lg7))), R = t2 + t1;
    return k * ln2hi - ((hfsq - (s * (hfsq + R) + k * ln2lo)) - f);
}
static double fm_ksin(double x, double y) { /* sin(x + y) for |x| <= pi/4, y the tail of the reduction */
    static const double S1 = -1.66666666666666324348e-01, S2 = 8.33333333332248946124e-03, S3 = -1.98412698298579493134e-04,
        S4 = 2.75573137070700676789e-06, S5 = -2.50507602534068634195e-08, S6 = 1.58969099521155010221e-10;
    double z = x * x, v = z * x, r = S2 + z * (S3 + z * (S4 + z * (S5 + z * S6)));
    return x - ((z * (0.5 * y - v * r) - y) - v * S1);
}
static double fm_kcos(double x, double y) {
    static const double C1 = 4.16666666666666019037e-02, C2 = -1.38888888888741095749e-03, C3 = 2.48015872894767294178e-05,
        C4 = -2.75573143513906633035e-07, C5 = 2.08757232129817482790e-09, C6 = -1.13596475577881948265e-11;
    double z = x * x, r = z * (C1 + z * (C2 + z * (C3 + z * (C4 + z * (C5 + z * C6))))), hz = 0.5 * z, w = 1.0 - hz;
    return w + (((1.0 - w) - hz) + (z * r - x * y));
}
static const u64 fm_2opi[21] = { /* 2/pi in binary, 1344 bits (computed with Machin's formula at 500 digits) */
    0xa2f9836e4e441529ULL, 0xfc2757d1f534ddc0ULL, 0xdb6295993c439041ULL, 0xfe5163abdebbc561ULL, 0xb7246e3a424dd2e0ULL, 0x06492eea09d1921cULL,
    0xfe1deb1cb129a73eULL, 0xe88235f52ebb4484ULL, 0xe99c7026b45f7e41ULL, 0x3991d639835339f4ULL, 0x9c845f8bbdf9283bULL, 0x1ff897ffde05980fULL,
    0xef2f118b5a0a6d1fULL, 0x6d367ecf27cb09b7ULL, 0x4f463f669e5fea2dULL, 0x7527bac7ebe5f17bULL, 0x3d0739f78a5292eaULL, 0x6bfb5fb11f8d5d08ULL,
    0x56033046fc7b6babULL, 0xf0cfbc209af4361dULL, 0xa9e391615ee61b08ULL };
static u64 fm_bits(int i) { /* the 64 bits of 2/pi from bit i on (bit 1 is the first after the point) */
    int w = (i - 1) >> 6, o = (i - 1) & 63; if (w >= 21) return 0; u64 a = fm_2opi[w], b = w + 1 < 21 ? fm_2opi[w + 1] : 0; return o ? a << o | b >> (64 - o) : a;
}
/* Payne-Hanek: x = M 2^E exactly (M < 2^53); x 2/pi mod 4 from the 192 bits of 2/pi that matter, by integer products */
static int fm_rem_big(double x, double *y0, double *y1) {
    int e; double m = frexp(fabs(x), &e); u64 M = (u64)ldexp(m, 53); int E = e - 53; /* |x| = M 2^E, E >= 0 here */
    int j0 = E - 2 > 0 ? E - 2 : 0, k = 192 - (E - j0); u64 B[3] = { fm_bits(j0 + 1), fm_bits(j0 + 65), fm_bits(j0 + 129) }; /* bits j0+1 .. j0+192 */
    /* P = M * B (B as a 192-bit integer, P[0] the top word); x 2/pi = P / 2^k mod 4 */
    unsigned __int128 t; u64 P[4]; t = (unsigned __int128)M * B[2]; P[3] = (u64)t; t >>= 64;
    t += (unsigned __int128)M * B[1]; P[2] = (u64)t; t >>= 64; t += (unsigned __int128)M * B[0]; P[1] = (u64)t; P[0] = (u64)(t >> 64);
#define FM_GET(lo) ((lo) <= -64 || (lo) >= 256 ? 0 : (lo) < 0 ? P[3] << -(lo) : ((lo) & 63) ? P[3 - ((lo) >> 6)] >> ((lo) & 63) | ((lo) >> 6 < 3 ? P[2 - ((lo) >> 6)] << (64 - ((lo) & 63)) : 0) : P[3 - ((lo) >> 6)])
    int n = (int)(FM_GET(k) & 3); u64 f1 = FM_GET(k - 64), f2 = FM_GET(k - 128);
#undef FM_GET
    int neg = 0; if (f1 >> 63) { n = (n + 1) & 3; f1 = ~f1; f2 = ~f2; neg = 1; } /* fraction above 1/2: take 1 - f, one more quarter turn */
    double fh = ldexp((double)(f1 >> 11), -53), fl = ldexp((double)(f1 & 0x7ff), -64) + ldexp((double)(f2 >> 11), -117);
    double hi = fh + fl, lo = fl - (hi - fh); /* f in double-double, f < 1/2 */
    static const double pio2_hi = 1.57079632679489655800e+00, pio2_lo = 6.12323399573676603587e-17;
    double c = 134217729.0, a1 = hi * c, ah = a1 - (a1 - hi), al = hi - ah, b1 = pio2_hi * c, bh = b1 - (b1 - pio2_hi), bl = pio2_hi - bh;
    double ph = hi * pio2_hi, pl = ((ah * bh - ph) + ah * bl + al * bh) + al * bl; pl += hi * pio2_lo + lo * pio2_hi; /* (hi + lo) pi/2, Dekker */
    double r = ph + pl, rl = pl - (r - ph); if (neg) { r = -r; rl = -rl; }
    if (x < 0) { r = -r; rl = -rl; n = (4 - n) & 3; }
    *y0 = r; *y1 = rl; return n;
}
static int fm_rem_pio2(double x, double *y0, double *y1) { /* x = n pi/2 + y0 + y1, |y0 + y1| <= pi/4; returns n mod 4 */
    static const double invpio2 = 6.36619772367581382433e-01, pio2_1 = 1.57079632673412561417e+00, pio2_1t = 6.07710050650619224932e-11,
        pio2_2 = 6.07710050630396597660e-11, pio2_2t = 2.02226624879595063154e-21;
    if (fabs(x) <= 0.785398163397448279) { *y0 = x; *y1 = 0; return 0; }
    if (fabs(x) >= 0x1p20) return fm_rem_big(x, y0, y1);
    double fn = floor(x * invpio2 + 0.5), r = x - fn * pio2_1, w = fn * pio2_1t, t = r;
    w = fn * pio2_2; r = t - w; w = fn * pio2_2t - ((t - r) - w); double y = r - w; /* fn < 2^20: pio2_1 and pio2_2 times fn are exact */
    *y0 = y; *y1 = (r - y) - w; return (int)((i64)fn & 3);
}
static double fm_sin(double x) {
    if (x != x || fabs(x) == 1.0 / 0.0) return 0.0 / 0.0; if (fabs(x) < 0x1p-27) return x;
    double a, b; int n = fm_rem_pio2(x, &a, &b);
    switch (n) { case 0: return fm_ksin(a, b); case 1: return fm_kcos(a, b); case 2: return -fm_ksin(a, b); default: return -fm_kcos(a, b); }
}
static double fm_cos(double x) {
    if (x != x || fabs(x) == 1.0 / 0.0) return 0.0 / 0.0; if (fabs(x) < 0x1p-27) return 1.0;
    double a, b; int n = fm_rem_pio2(x, &a, &b);
    switch (n) { case 0: return fm_kcos(a, b); case 1: return -fm_ksin(a, b); case 2: return -fm_kcos(a, b); default: return fm_ksin(a, b); }
}
static double fm_tan(double x) {
    if (x != x || fabs(x) == 1.0 / 0.0) return 0.0 / 0.0; if (fabs(x) < 0x1p-27) return x;
    double a, b; int n = fm_rem_pio2(x, &a, &b); double s = fm_ksin(a, b), c = fm_kcos(a, b);
    return n & 1 ? -c / s : s / c;
}
static double fm_atan(double x) {
    static const double atanhi[] = { 4.63647609000806093515e-01, 7.85398163397448278999e-01, 9.82793723247329054082e-01, 1.57079632679489655800e+00 },
        atanlo[] = { 2.26987774529616870924e-17, 3.06161699786838301793e-17, 1.39033110312309984516e-17, 6.12323399573676603587e-17 },
        aT[] = { 3.33333333333329318027e-01, -1.99999999998764832476e-01, 1.42857142725034663711e-01, -1.11111104054623557880e-01,
                 9.09088713343650656196e-02, -7.69187620504482999495e-02, 6.66107313738753120669e-02, -5.83357013379057348645e-02,
                 4.97687799461593236017e-02, -3.65315727442169155270e-02, 1.62858201153657823623e-02 };
    if (x != x) return x; double ax = fabs(x); int id;
    if (ax >= 0x1p66) return x > 0 ? atanhi[3] + atanlo[3] : -atanhi[3] - atanlo[3];
    if (ax < 0.4375) { if (ax < 0x1p-29) return x; id = -1; }
    else if (ax < 1.1875) { if (ax < 0.6875) { id = 0; ax = (2.0 * ax - 1.0) / (2.0 + ax); } else { id = 1; ax = (ax - 1.0) / (ax + 1.0); } }
    else if (ax < 2.4375) { id = 2; ax = (ax - 1.5) / (1.0 + 1.5 * ax); }
    else { id = 3; ax = -1.0 / ax; }
    double z = ax * ax, w = z * z;
    double s1 = z * (aT[0] + w * (aT[2] + w * (aT[4] + w * (aT[6] + w * (aT[8] + w * aT[10]))))), s2 = w * (aT[1] + w * (aT[3] + w * (aT[5] + w * (aT[7] + w * aT[9]))));
    if (id < 0) return x - x * (s1 + s2);
    double r = atanhi[id] - ((ax * (s1 + s2) - atanlo[id]) - ax);
    return x < 0 ? -r : r;
}
static double fm_atan2(double y, double x) {
    static const double pi = 3.1415926535897931160e+00, pi_lo = 1.2246467991473531772e-16, pio2 = 1.5707963267948965580e+00;
    if (x != x || y != y) return x + y;
    if (x == 1.0) return fm_atan(y);
    int ys = signbit(y), xs = signbit(x);
    if (y == 0) return xs ? (ys ? -pi : pi) : y; /* atan2(+-0, -x) = +-pi, atan2(+-0, +x) = +-0 */
    if (x == 0) return ys ? -pio2 : pio2;
    if (fabs(x) == 1.0 / 0.0) { if (fabs(y) == 1.0 / 0.0) { double r = xs ? 3 * pi / 4 : pi / 4; return ys ? -r : r; } return xs ? (ys ? -pi : pi) : (ys ? -0.0 : 0.0); }
    if (fabs(y) == 1.0 / 0.0) return ys ? -pio2 : pio2;
    double z = fm_atan(fabs(y / x));
    if (!xs) return ys ? -z : z;
    double r = pi - (z - pi_lo); return ys ? -r : r;
}
static double fm_pow(double x, double y) {
    if (y == 0) return 1.0; if (x == 1.0) return 1.0; if (x != x || y != y) return x + y;
    double yi = floor(y); int yint = yi == y, yodd = yint && fabs(y) < 0x1p53 && fmod(y, 2.0) != 0;
    if (fabs(y) == 1.0 / 0.0) { double ax = fabs(x); if (ax == 1.0) return 1.0; return (ax > 1.0) == (y > 0) ? 1.0 / 0.0 : 0.0; }
    if (x == 0) { if (y < 0) return yodd ? (signbit(x) ? -1.0 / 0.0 : 1.0 / 0.0) : 1.0 / 0.0; return yodd ? x : 0.0; }
    if (fabs(x) == 1.0 / 0.0) { if (x > 0) return y > 0 ? x : 0.0; return y > 0 ? (yodd ? x : -x) : (yodd ? -0.0 : 0.0); }
    if (x < 0 && !yint) return 0.0 / 0.0;
    if (y == 0.5 && x > 0) return sqrt(x); /* correctly rounded, so exact squares stay exact */
    double ax = fabs(x), r;
    if (yint && fabs(y) <= 64) { /* exact squaring for small integer powers: no log/exp error */
        i64 n = (i64)fabs(y); double b = ax; r = 1.0; while (n) { if (n & 1) r *= b; b *= b; n >>= 1; } if (y < 0) r = 1.0 / r; }
    else { /* exp(y log x), log x and the product in double-double, so the result keeps about 1 ulp */
        static const double ln2hi = 6.93147180369123816490e-01, ln2lo = 1.90821492927058770002e-10,
            Lg1 = 6.666666666666735130e-01, Lg2 = 3.999999999940941908e-01, Lg3 = 2.857142874366239149e-01, Lg4 = 2.222219843214978396e-01,
            Lg5 = 1.818357216161805012e-01, Lg6 = 1.531383769920937332e-01, Lg7 = 1.479819860511658591e-01, C = 134217729.0;
        int e; double m = frexp(ax, &e); if (m < 0.70710678118654752440) { m *= 2; e--; }
        double f = m - 1.0, d = 2.0 + f, dl = f - (d - 2.0), sh = f / d; /* s = f / (2 + f) as sh + sl */
        double p1 = sh * C, shh = p1 - (p1 - sh), shl = sh - shh, q1 = d * C, dh = q1 - (q1 - d), dlo = d - dh;
        double prod = sh * d, perr = ((shh * dh - prod) + shh * dlo + shl * dh) + shl * dlo; double sl = ((f - prod) - perr - sh * dl) / d;
        double z = sh * sh, w = z * z, R = w * (Lg2 + w * (Lg4 + w * Lg6)) + z * (Lg1 + w * (Lg3 + w * (Lg5 + w * Lg7)));
        double k = e, a = k * ln2hi, b = 2.0 * sh, Lh = a + b, Ll = (a - Lh) + b + (k * ln2lo + 2.0 * sl + sh * R); /* log x = Lh + Ll */
        double L = Lh + Ll; Ll = Ll - (L - Lh); Lh = L;
        double y1 = y * C, yh = y1 - (y1 - y), yl = y - yh, l1 = Lh * C, lh = l1 - (l1 - Lh), ll = Lh - lh;
        double ph = y * Lh, pl = ((yh * lh - ph) + yh * ll + yl * lh) + yl * ll + y * Ll; /* y log x = ph + pl */
        if (ph > 709.8) r = 1.0 / 0.0; else if (ph < -745.2) r = 0.0; else { r = fm_exp(ph); r = r + r * pl; } }
    return x < 0 && yodd ? -r : r;
}
