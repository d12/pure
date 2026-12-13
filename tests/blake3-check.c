/* Checks src/blake3.c against the official BLAKE3 test vectors (tests/blake3-vectors.txt:
 * input length, then the 131-byte extended output; input byte i is i % 251).  `make blake3-check` */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
typedef uint64_t u64; typedef uint32_t u32; typedef uint8_t u8;
typedef struct { u64 a, b; } H;
#include "../src/blake3.c"
int main(void) {
    static u8 in[1 << 17]; for (int i = 0; i < (int)sizeof in; i++) in[i] = i % 251;
    int len, ok = 0, bad = 0; char hex[1024];
    while (scanf("%d %1000s", &len, hex) == 2) {
        size_t ol = strlen(hex) / 2; u8 out[512]; char got[1024]; blake3(in, len, out, ol);
        for (size_t i = 0; i < ol; i++) sprintf(got + 2 * i, "%02x", out[i]);
        if (strcmp(got, hex)) { bad++; printf("MISMATCH at input length %d\n", len); } else ok++;
    }
    printf("blake3: %d vectors ok, %d bad\n", ok, bad); return bad || !ok;
}
