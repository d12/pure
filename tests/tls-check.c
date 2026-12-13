/* Checks src/crypto.c and src/tls.c.  `make tls-check` runs the published vectors (FIPS 180 SHA, RFC 4231
 * HMAC, RFC 5869 HKDF, the GCM spec's AES-128-GCM cases, RFC 7748 X25519).  With arguments it is a TLS 1.3
 * client for interop runs (tests/tls-interop.sh): tls-check HOST PORT CAFILE [NAME] fetches / over TLS and
 * prints the reply; with $TLS_PROXY=host:port it tunnels through an HTTP CONNECT proxy first. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netdb.h>
typedef int64_t i64; typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;
static void die(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("oom"); return p; }
static void *xcalloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s); if (!p) die("oom"); return p; }
typedef struct { char *p; size_t n, cap; } Buf;
static void bput(Buf *b, const void *s, size_t n) { if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); } if (n) memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0; }
static void bprintf(Buf *b, const char *f, ...) { char tmp[4096]; va_list a; va_start(a, f); int n = vsnprintf(tmp, sizeof tmp, f, a); va_end(a); bput(b, tmp, n); }
#include "../src/crypto.c"
#include "../src/tls.c"
#include "../src/sign.c"
static int bad, ok;
static void hex(const u8 *p, size_t n, char *o) { for (size_t i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", p[i]); }
static void check(const char *name, const u8 *got, size_t n, const char *want) { char h[1024]; hex(got, n, h); if (strcmp(h, want)) { bad++; printf("MISMATCH %s\n  got  %s\n  want %s\n", name, h, want); } else ok++; }
static size_t fromhex(const char *h, u8 *o) { size_t n = strlen(h) / 2; unhex(o, h, n); return n; }
static int vectors(void) {
    u8 o[128], k[256], m[256], a[64], iv[12], c[256];
    sha256("abc", 3, o); check("sha256 abc", o, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char *l = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"; sha256(l, strlen(l), o); check("sha256 448", o, 32, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    { static u8 mil[1000000]; memset(mil, 'a', sizeof mil); Sha256 s; sha256_init(&s); for (int i = 0; i < 1000; i++) sha256_up(&s, mil + i * 1000, 1000); sha256_fin(&s, o);
      check("sha256 million a", o, 32, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
      hash_n(64, mil, sizeof mil, o); check("sha512 million a", o, 64, "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973ebde0ff244877ea60a4cb0432ce577c31beb009c5c2c49aa2e4eadb217ad8cc09b"); }
    hash_n(64, "abc", 3, o); check("sha512 abc", o, 64, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    hash_n(48, "abc", 3, o); check("sha384 abc", o, 48, "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
    hmac256((const u8 *)"Jefe", 4, "what do ya want for nothing?", 28, o); check("hmac rfc4231 2", o, 32, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    memset(k, 0xaa, 131); hmac256(k, 131, "Test Using Larger Than Block-Size Key - Hash Key First", 54, o); check("hmac rfc4231 6", o, 32, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    { u8 ikm[22], salt[13], info[10], prk[32]; memset(ikm, 0x0b, 22); for (int i = 0; i < 13; i++) salt[i] = i; for (int i = 0; i < 10; i++) info[i] = 0xf0 + i;
      hkdf_extract(salt, 13, ikm, 22, prk); check("hkdf prk", prk, 32, "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5");
      hkdf_expand(prk, info, 10, o, 42); check("hkdf okm", o, 42, "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"); }
    { Gcm g; memset(k, 0, 16); gcm_init(&g, k); memset(iv, 0, 12); memset(m, 0, 16); gcm_seal(&g, iv, 0, 0, m, 16, c);
      check("gcm 2", c, 32, "0388dace60b6a392f328c2b971b2fe78ab6e47d42cec13bdf53a67b21257bddf");
      fromhex("feffe9928665731c6d6a8f9467308308", k); gcm_init(&g, k); fromhex("cafebabefacedbaddecaf888", iv);
      size_t mn = fromhex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", m), an = fromhex("feedfacedeadbeeffeedfacedeadbeefabaddad2", a);
      gcm_seal(&g, iv, a, an, m, mn, c); check("gcm 4", c, mn + 16, "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e0915bc94fbc3221a5db94fae95ae7121a47");
      u8 back[256]; if (!gcm_open(&g, iv, a, an, c, mn + 16, back) || memcmp(back, m, mn)) { bad++; puts("MISMATCH gcm open"); } else ok++;
      c[3] ^= 1; if (gcm_open(&g, iv, a, an, c, mn + 16, back)) { bad++; puts("MISMATCH gcm forged"); } else ok++; }
    { u8 s[32], u[32]; fromhex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4", s); fromhex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c", u);
      x25519(o, s, u); check("x25519 1", o, 32, "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");
      fromhex("4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0ea01d42ca4169e7918ba0d", s); fromhex("e5210f12786811d3f4b7959d0538ae2c31dbe7106fc03c3efc4cd549c715a493", u);
      x25519(o, s, u); check("x25519 2", o, 32, "95cbde9476e8907d7aade45cb4b873f88b595a68799fa152e6f8f7647aac7957"); /* RFC 7748 5.2 second vector */
      u8 nine[32] = { 9 }; fromhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", s); x25519(o, s, nine); check("x25519 alice", o, 32, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
      u8 kk[32], uu[32]; memcpy(kk, nine, 32); memcpy(uu, nine, 32); for (int i = 0; i < 1000; i++) { x25519(o, kk, uu); memcpy(uu, kk, 32); memcpy(kk, o, 32); }
      check("x25519 1000 iterations", kk, 32, "684cf59ba83309552800ef566f2f4d3c1c3887c49360e3875f2eb94d99532c51"); }
    { /* the GET example of the S3 SigV4 documentation ("Signature Calculations for the Authorization Header") */
      const char *e = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
      Hdr h[4] = { { "host", 4, (u8 *)"examplebucket.s3.amazonaws.com", 30 }, { "range", 5, (u8 *)"bytes=0-9", 9 }, { "x-amz-content-sha256", 20, (u8 *)e, 64 }, { "x-amz-date", 10, (u8 *)"20130524T000000Z", 16 } };
      Buf b = { 0 }; aws4_sign("AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", "us-east-1", "s3", "20130524T000000Z", "GET", (u8 *)"/test.txt", 9, 0, 0, h, 4, e, &b);
      if (!strstr(b.p, "Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41") || !strstr(b.p, "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date,")) { bad++; printf("MISMATCH sigv4 s3 get: %s", b.p); } else ok++; free(b.p); }
    { u8 mb[1 << 20]; memset(mb, 7, sizeof mb); Gcm g; memset(k, 1, 16); gcm_init(&g, k); u8 *ct = xmalloc(sizeof mb + 16); double t0 = now(); for (int i = 0; i < 64; i++) gcm_seal(&g, iv, 0, 0, mb, sizeof mb, ct);
      double t1 = now(); u8 s[32], p[32]; memset(s, 3, 32); memset(p, 9, 32); for (int i = 0; i < 100; i++) x25519(o, s, p); double t2 = now();
      printf("aes-128-gcm %.0f MB/s, x25519 %.1f us\n", 64 / (t1 - t0), (t2 - t1) * 1e4); free(ct); }
    printf("tls-check: %d vectors ok, %d bad\n", ok, bad); return bad != 0;
}
static int dial(const char *host, const char *port) {
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai; if (getaddrinfo(host, port, &hints, &ai)) die("cannot resolve %s", host);
    int fd = socket(AF_INET, SOCK_STREAM, 0); if (connect(fd, ai->ai_addr, ai->ai_addrlen)) die("cannot connect to %s:%s", host, port); freeaddrinfo(ai); return fd;
}
int main(int argc, char **argv) {
    if (argc < 4) return vectors();
    const char *host = argv[1], *port = argv[2], *name = argc > 4 ? argv[4] : host; if (!tls_load_ca(argv[3])) die("no certificates in %s", argv[3]);
    char *px = getenv("TLS_PROXY"); int fd;
    if (px) { char ph[256]; snprintf(ph, sizeof ph, "%s", px); char *co = strrchr(ph, ':'); *co = 0; fd = dial(ph, co + 1);
        char rq[512]; int n = snprintf(rq, sizeof rq, "CONNECT %s:%s HTTP/1.1\r\nHost: %s:%s\r\n\r\n", name, port, name, port); if (write(fd, rq, n) != n) die("proxy");
        char rb[4096]; size_t got = 0; while (!memmem(rb, got, "\r\n\r\n", 4)) { ssize_t r = read(fd, rb + got, sizeof rb - got); if (r <= 0) die("proxy closed"); got += r; }
        if (memcmp(rb + 9, "200", 3)) die("proxy said %.40s", rb); }
    else fd = dial(host, port);
    double t0 = now(); Tls *t = tls_new(name); int sent_req = 0; char rq[512]; snprintf(rq, sizeof rq, "GET / HTTP/1.1\r\nhost: %s\r\nconnection: close\r\n\r\n", name);
    for (;;) {
        if (t->out.n) { if (write(fd, t->out.p, t->out.n) != (ssize_t)t->out.n) die("write"); t->out.n = 0; }
        if (t->st == 3 && !sent_req) { printf("handshake ok in %.2f ms, %d certificates\n", (now() - t0) * 1e3, t->nchain); tls_send(t, rq, strlen(rq)); sent_req = 1; continue; }
        u8 b[16384]; ssize_t r = read(fd, b, sizeof b); if (r <= 0) break;
        if (tls_feed(t, b, r)) { printf("TLS FAILED: %s\n", t->err); return 1; }
        if (t->st == 4) break; }
    if (t->st < 3) { printf("TLS FAILED: connection closed during the handshake (%s)\n", t->err ? t->err : "no error"); return 1; }
    fwrite(t->app.p, 1, t->app.n < 300 ? t->app.n : 300, stdout); printf("\n[%zu bytes of application data]\n", t->app.n); return 0;
}
