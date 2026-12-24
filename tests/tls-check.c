/* Checks src/crypto.c and src/tls.c.  `make tls-check` runs the published vectors (FIPS 180 SHA, RFC 4231
 * HMAC, RFC 5869 HKDF, the GCM spec's AES-128-GCM cases, RFC 7748 X25519, RFC 6979 ES256, NIST CAVS P-256 ECDH, RFC 8291
 * keys, RS256 against OpenSSL on tests/rsa-test.pem).  With arguments it is a TLS 1.3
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
#ifndef PURE_OWN_CRYPTO
#include <openssl/aead.h>
#include <openssl/bn.h>
#include <openssl/curve25519.h>
#include <openssl/ec.h>
#include <openssl/ec_key.h>
#include <openssl/ecdh.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/hkdf.h>
#include <openssl/hmac.h>
#include <openssl/nid.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif
typedef int64_t i64; typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;
static void die(const char *f, ...) { va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("oom"); return p; }
static void *xcalloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s); if (!p) die("oom"); return p; }
typedef struct { char *p; size_t n, cap; } Buf;
static void bput(Buf *b, const void *s, size_t n) { if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); } if (n) memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0; }
static void bprintf(Buf *b, const char *f, ...) { char tmp[4096]; va_list a; va_start(a, f); int n = vsnprintf(tmp, sizeof tmp, f, a); va_end(a); bput(b, tmp, n); }
#include "../src/crypto.c"
#include "../src/foreign.c"
#include "../src/tls.c"
#include "../src/foreign_tls.c"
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
    { /* P-256 with private keys: RFC 6979 A.2.5 (key, public key, ES256 of "sample" and "test"), NIST CAVS ECC CDH P-256 #0,
       * RFC 8291 section 5 (both parties derive the same secret), and keys read from PEM and base64url */
      u8 d[32], pub[65], peer[65], sig[64], z1[32], z2[32]; fromhex("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721", d);
      if (!p256_pub(d, pub)) { bad++; puts("MISMATCH p256 pub"); } else check("p256 rfc6979 public key", pub, 65, "0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb67903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299");
      p256_sign(d, (const u8 *)"sample", 6, sig); check("es256 rfc6979 sample", sig, 64, "efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8");
      p256_sign(d, (const u8 *)"test", 4, sig); check("es256 rfc6979 test", sig, 64, "f1abb023518351cd71d881567b1ea663ed3efcf6c5132b354f28d3b0b7d38367019f4113742a2b14bd25926b49c649155f267e60d3814b4c0cc84250e46f0083");
      u8 hs[32]; sha256("test", 4, hs); if (!ecdsa_verify(0, pub, 65, hs, 32, sig, 32, sig + 32, 32)) { bad++; puts("MISMATCH es256 does not verify"); } else ok++;
      sig[5] ^= 1; if (ecdsa_verify(0, pub, 65, hs, 32, sig, 32, sig + 32, 32)) { bad++; puts("MISMATCH es256 forged verifies"); } else ok++;
      fromhex("7d7dc5f71eb29ddaf80d6214632eeae03d9058af1fb6d22ed80badb62bc1a534", d);
      fromhex("04700c48f77f56584c5cc632ca65640db91b6bacce3a4df6b42ce7cc838833d287db71e509e3fd9b060ddb20ba5c51dcc5948d46fbf640dfe0441782cab85fa4ac", peer);
      p256_pub(d, pub); check("p256 cavs cdh public", pub, 65, "04ead218590119e8876b29146ff89ca61770c4edbbf97d38ce385ed281d8a6b23028af61281fd35e2fa7002523acc85a429cb06ee6648325389f59edfce1405141");
      if (!p256_ecdh(d, peer, 65, z1)) { bad++; puts("MISMATCH ecdh refused"); } else check("p256 cavs cdh shared", z1, 32, "46fc62106420ff012e54a434fbdd2d25ccc5852060561e68040dd7778997bd7b");
      peer[64] ^= 1; if (p256_ecdh(d, peer, 65, z1)) { bad++; puts("MISMATCH ecdh took a point off the curve"); } else ok++;
      PKey ka, kb; const char *ra = "q1dXpw3UpT5VOmu_cf_v6ih07Aems3njxI-JWgLcM94", *sa = "yfWPiYE-n46HLnH0KqZOF1fJJU3MYrct3AELtAQ-oRw"; u8 pa[65], pb[65];
      if (!pkey_parse((const u8 *)ra, strlen(ra), &ka) || !pkey_parse((const u8 *)sa, strlen(sa), &kb) || ka.kind != 2) { bad++; puts("MISMATCH base64url keys"); }
      else { p256_pub(ka.ec, pa); p256_pub(kb.ec, pb); u8 want[65]; pem_b64("BCVxsr7N_eNgVRqvHtD0zTZsEc6-VV-JvLexhqUzORcxaOzi6-AYWXvTBHm4bjyPjs7Vd8pZGH6SRpkNtoIAiw4", 87, want, 65); char wh[200]; hex(want, 65, wh);
        check("rfc8291 receiver public", pa, 65, wh); pem_b64("BP4z9KsN6nGRTbVYI_c7VJSPQTBtkgcy27mlmlMoZIIgDll6e3vCYLocInmYWAmS6TlzAC8wEqKK6PBru3jl7A8", 87, want, 65); hex(want, 65, wh);
        check("rfc8291 sender public", pb, 65, wh); p256_ecdh(ka.ec, pb, 65, z1); p256_ecdh(kb.ec, pa, 65, z2); char h2[80]; hex(z2, 32, h2); check("rfc8291 shared secret agrees", z1, 32, h2); }
      FILE *f = fopen("tests/ec-test.pem", "rb"); u8 fb[8192]; size_t fn = f ? fread(fb, 1, sizeof fb, f) : 0; if (f) fclose(f);
      if (!pkey_parse(fb, fn, &ka) || ka.kind != 2) { bad++; puts("MISMATCH pkcs8 ec key"); } else check("pkcs8 ec key", ka.ec, 32, "c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721");
      f = fopen("tests/rsa-test.pem", "rb"); fn = f ? fread(fb, 1, sizeof fb, f) : 0; if (f) fclose(f); u8 rs[512]; size_t rn;
      if (!pkey_parse(fb, fn, &ka) || ka.kind != 1 || !rsa_sign256(&ka, (const u8 *)"pure rs256 vector", 17, rs, &rn)) { bad++; puts("MISMATCH rsa key or signing"); }
      else { check("rs256 against openssl dgst -sign", rs, rn, "4c852c6e7016c94d0ff6f38a9efdc792d1c512659465c10a2aa60e0c86927a28496137fa331e820bc775557e51e30d4b2b44fd56e37da2d68ece4aae1e48d2ea8d85f5484a9c3084cadf048cff4af81ef9e4743c2d6d61a0a725b98b868118b963169dade160dbbb0974830f56e818c60a6ea445892a49b363e618b3cdfc1a3935d3cf86fc1e2c2e2547e988e1bed06c986b3d93cd98713046b56ce88a66af738a456a33540791937a714f7ef3d508f4d4967a477433869f9457a08932d53ff9354fe8941cd6132f7146dde863c39c843b6dff87d599a4f67ac43c318264a5928d93ae7165d9b082f03853dac6c8c192ea530dbe3c58b9065bfc22e669c4accc"); }
      double t0 = now(); for (int i = 0; i < 100; i++) p256_sign(d, (const u8 *)"x", 1, sig); double t1 = now(); for (int i = 0; i < 100; i++) p256_ecdh(d, pub, 65, z1); double t2 = now();
      if (ka.kind == 1) for (int i = 0; i < 10; i++) rsa_sign256(&ka, (const u8 *)"x", 1, rs, &rn); double t3 = now();
      printf("es256 sign %.0f us, p256 ecdh %.0f us, rs256 sign (2048) %.1f ms\n", (t1 - t0) * 1e4, (t2 - t1) * 1e4, (t3 - t2) * 1e2); }
    { /* the GET example of the S3 SigV4 documentation ("Signature Calculations for the Authorization Header") */
      const char *e = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
      Hdr h[4] = { { "host", 4, (u8 *)"examplebucket.s3.amazonaws.com", 30 }, { "range", 5, (u8 *)"bytes=0-9", 9 }, { "x-amz-content-sha256", 20, (u8 *)e, 64 }, { "x-amz-date", 10, (u8 *)"20130524T000000Z", 16 } };
      Buf b = { 0 }; aws4_sign("AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", "us-east-1", "s3", "20130524T000000Z", "GET", (u8 *)"/test.txt", 9, 0, 0, h, 4, e, &b);
      if (!strstr(b.p, "Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41") || !strstr(b.p, "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date,")) { bad++; printf("MISMATCH sigv4 s3 get: %s", b.p); } else ok++; free(b.p); }
    { u8 mb[1 << 20]; memset(mb, 7, sizeof mb); Gcm g; memset(k, 1, 16); gcm_init(&g, k); u8 *ct = xmalloc(sizeof mb + 16); double t0 = now(); for (int i = 0; i < 64; i++) gcm_seal(&g, iv, 0, 0, mb, sizeof mb, ct);
      double t1 = now(); u8 s[32], p[32]; memset(s, 3, 32); memset(p, 9, 32); for (int i = 0; i < 100; i++) x25519(o, s, p); double t2 = now();
      printf("aes-128-gcm %.0f MB/s, x25519 %.1f us\n", 64 / (t1 - t0), (t2 - t1) * 1e4); free(ct); }
    printf("tls-check (%s): %d vectors ok, %d bad\n", fx_name(), ok, bad); return bad != 0;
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
        if (t->st == 3 && !sent_req) { printf("handshake ok in %.2f ms (%s)\n", (now() - t0) * 1e3, fx_name()); tls_send(t, rq, strlen(rq)); sent_req = 1; continue; }
        u8 b[16384]; ssize_t r = read(fd, b, sizeof b); if (r <= 0) break;
        if (tls_feed(t, b, r)) { printf("TLS FAILED: %s\n", t->err); return 1; }
        if (t->st == 4) break; }
    if (t->st < 3) { printf("TLS FAILED: connection closed during the handshake (%s)\n", t->err ? t->err : "no error"); return 1; }
    fwrite(t->app.p, 1, t->app.n < 300 ? t->app.n : 300, stdout); printf("\n[%zu bytes of application data]\n", t->app.n); return 0;
}
