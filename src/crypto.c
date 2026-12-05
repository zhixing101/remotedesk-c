#include "crypto.h"
#include "common.h"
#include "monocypher.h"

static const char CPACE_DSI[] = "RemoteDesk-CPace-X25519-v2";

static int is_zero32(const uint8_t *p) {
    uint8_t acc = 0;
    int i;
    for (i = 0; i < 32; i++) acc |= p[i];
    return acc == 0;
}

static void generator(uint8_t G[32], const char *password, const uint8_t sid[32]) {
    crypto_blake2b_ctx ctx;
    uint8_t h[64], len[4];
    size_t pl = strlen(password);
    wr32(len, (uint32_t)pl);
    crypto_blake2b_init(&ctx, 64);
    crypto_blake2b_update(&ctx, (const uint8_t *)CPACE_DSI, sizeof(CPACE_DSI) - 1);
    crypto_blake2b_update(&ctx, len, 4);
    crypto_blake2b_update(&ctx, (const uint8_t *)password, pl);
    crypto_blake2b_update(&ctx, sid, 32);
    crypto_blake2b_final(&ctx, h);
    crypto_elligator_map(G, h); /* 把哈希映射为 Curve25519 上的点，离散对数未知 */
    crypto_wipe(h, sizeof(h));
}

int rd_cpace_start(uint8_t secret[32], uint8_t pub[32], const char *password, const uint8_t sid[32]) {
    uint8_t G[32];
    generator(G, password, sid);
    rd_random(secret, 32);
    crypto_x25519(pub, secret, G);
    crypto_wipe(G, sizeof(G));
    return is_zero32(pub) ? -1 : 0;
}

int rd_cpace_finish(uint8_t isk[64], const uint8_t secret[32], const uint8_t their_pub[32],
                    const uint8_t sid[32], const uint8_t ya[32], const uint8_t yb[32]) {
    uint8_t K[32];
    crypto_blake2b_ctx ctx;
    if (is_zero32(their_pub)) return -1;
    crypto_x25519(K, secret, their_pub);
    if (is_zero32(K)) return -1; /* 低阶点攻击 */
    crypto_blake2b_init(&ctx, 64);
    crypto_blake2b_update(&ctx, (const uint8_t *)"RD-ISK", 6);
    crypto_blake2b_update(&ctx, sid, 32);
    crypto_blake2b_update(&ctx, ya, 32);
    crypto_blake2b_update(&ctx, yb, 32);
    crypto_blake2b_update(&ctx, K, 32);
    crypto_blake2b_final(&ctx, isk);
    crypto_wipe(K, sizeof(K));
    return 0;
}

void rd_kdf(uint8_t *out, size_t n, const uint8_t isk[64], const char *label) {
    crypto_blake2b_keyed(out, n, isk, 64, (const uint8_t *)label, strlen(label));
}

int rd_ct_equal16(const uint8_t a[16], const uint8_t b[16]) { return crypto_verify16(a, b) == 0; }
void rd_wipe(void *p, size_t n) { crypto_wipe(p, n); }

static void make_nonce(uint8_t nonce[24], uint8_t dir, uint64_t ctr) {
    memset(nonce, 0, 24);
    nonce[0] = dir;
    wr64(nonce + 16, ctr);
}

int rd_seal(rd_sealer *s, uint8_t *out, const uint8_t *ad, size_t adlen, const uint8_t *in, size_t n) {
    uint8_t nonce[24];
    uint64_t ctr = s->counter++;
    wr64(out, ctr);
    make_nonce(nonce, s->dir, ctr);
    crypto_aead_lock(out + 8, out + 8 + n, s->key, nonce, ad, adlen, in, n);
    return (int)(n + 24);
}

int rd_open(const uint8_t key[32], uint8_t dir, uint8_t *out, const uint8_t *ad, size_t adlen,
            const uint8_t *in, size_t n) {
    uint8_t nonce[24];
    size_t clen;
    if (n < 24) return -1;
    clen = n - 24;
    make_nonce(nonce, dir, rd64(in));
    if (crypto_aead_unlock(out, in + 8 + clen, key, nonce, ad, adlen, in + 8, clen) != 0) return -1;
    return (int)clen;
}
