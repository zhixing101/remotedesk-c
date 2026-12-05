/* 密码学：CPace（基于 X25519 的口令认证密钥交换）+ XChaCha20-Poly1305 分包加密。
 *
 * 为什么用 PAKE：普通“用密码派生密钥”的方案，任何截获握手数据的人（包括服务器）
 * 都可以离线暴力猜密码。CPace 下每次握手只能在线验证“一个”猜测，
 * 配合被控端的失败次数锁定，暴力破解在实践上不可行。 */
#ifndef RD_CRYPTO_H
#define RD_CRYPTO_H
#include <stdint.h>
#include <stddef.h>

/* 生成本方 CPace 密钥对：G = Elligator2(BLAKE2b(密码, sid))，pub = X25519(secret, G) */
int  rd_cpace_start(uint8_t secret[32], uint8_t pub[32], const char *password, const uint8_t sid[32]);
/* 计算会话主密钥 isk（64 字节）。失败返回 -1（对方公钥非法） */
int  rd_cpace_finish(uint8_t isk[64], const uint8_t secret[32], const uint8_t their_pub[32],
                     const uint8_t sid[32], const uint8_t ya[32], const uint8_t yb[32]);
/* 从 isk 派生子密钥/确认码 */
void rd_kdf(uint8_t *out, size_t n, const uint8_t isk[64], const char *label);
int  rd_ct_equal16(const uint8_t a[16], const uint8_t b[16]);
void rd_wipe(void *p, size_t n);

/* 分包加密：输出 计数器[8] 密文 MAC[16]，返回输出长度 */
typedef struct { uint8_t key[32]; uint64_t counter; uint8_t dir; } rd_sealer;
int  rd_seal(rd_sealer *s, uint8_t *out, const uint8_t *ad, size_t adlen, const uint8_t *in, size_t n);
/* 解密，返回明文长度，失败返回 -1 */
int  rd_open(const uint8_t key[32], uint8_t dir, uint8_t *out, const uint8_t *ad, size_t adlen,
             const uint8_t *in, size_t n);

#endif
