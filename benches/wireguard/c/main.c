#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/params.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RING_BLOCKS 32u
#define RING_MASK (RING_BLOCKS - 1u)
#define WINDOW_SIZE ((RING_BLOCKS - 1u) * 64u)
#define REJECT_AFTER (UINT64_MAX - (1ULL << 13))
#define TAI64_BASE 0x400000000000000aULL

typedef struct {
    uint64_t last;
    uint64_t ring[RING_BLOCKS];
} replay_filter;

static inline int replay_check(const replay_filter *f, uint64_t c) {
    if (c >= REJECT_AFTER) return 0;
    if (c > f->last) return 1;
    if (f->last - c > WINDOW_SIZE) return 0;
    return (f->ring[(c >> 6) & RING_MASK] & (1ULL << (c & 63u))) == 0;
}

static inline void replay_update(replay_filter *f, uint64_t c) {
    if (c > f->last) {
        uint64_t cur = c >> 6;
        uint64_t top = f->last >> 6;
        uint64_t diff = cur - top;
        if (diff > RING_BLOCKS) diff = RING_BLOCKS;
        for (uint64_t i = 1; i <= diff; i++) {
            f->ring[(top + i) & RING_MASK] = 0;
        }
        f->last = c;
    }
    f->ring[(c >> 6) & RING_MASK] |= (1ULL << (c & 63u));
}

static void die(const char *msg) {
    fprintf(stderr, "fatal: %s\n", msg);
    exit(1);
}

static inline uint32_t load_le32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static inline uint64_t load_le64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
static inline void store_le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void store_le64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static inline uint64_t load_be64(const uint8_t *p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) |
           ((uint64_t)p[3] << 32) | ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}
static inline void store_be64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - i * 8));
}
static inline void store_be32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - i * 8));
}
static inline uint64_t rotl64(uint64_t x, unsigned r) { return (x << r) | (x >> (64 - r)); }

static void b2s_hash2(const uint8_t *a, size_t al, const uint8_t *b, size_t bl, uint8_t out[32]) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned int olen = 0;
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_blake2s256(), NULL) != 1 ||
        (al && EVP_DigestUpdate(ctx, a, al) != 1) ||
        (bl && EVP_DigestUpdate(ctx, b, bl) != 1) ||
        EVP_DigestFinal_ex(ctx, out, &olen) != 1 || olen != 32) {
        die("b2s_hash2");
    }
    EVP_MD_CTX_free(ctx);
}

static void b2s_mac16(const uint8_t key[32], const uint8_t *data, size_t dl, uint8_t out[16]) {
    EVP_MAC *mac = EVP_MAC_fetch(NULL, "BLAKE2SMAC", NULL);
    EVP_MAC_CTX *ctx = mac ? EVP_MAC_CTX_new(mac) : NULL;
    size_t sz = 16;
    OSSL_PARAM params[2] = {
        OSSL_PARAM_construct_size_t("size", &sz),
        OSSL_PARAM_construct_end(),
    };
    size_t olen = 0;
    if (!ctx || EVP_MAC_init(ctx, key, 32, params) != 1 ||
        EVP_MAC_update(ctx, data, dl) != 1 ||
        EVP_MAC_final(ctx, out, &olen, 16) != 1 || olen != 16) {
        die("b2s_mac16");
    }
    EVP_MAC_CTX_free(ctx);
    EVP_MAC_free(mac);
}

static void hmac_b2s(const uint8_t key[32], const uint8_t *a, size_t al,
                     const uint8_t *b, size_t bl, uint8_t out[32]) {
    uint8_t ipad[64], opad[64], ih[32];
    memset(ipad, 0x36, 64);
    memset(opad, 0x5c, 64);
    for (int i = 0; i < 32; i++) {
        ipad[i] ^= key[i];
        opad[i] ^= key[i];
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned int olen = 0;
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_blake2s256(), NULL) != 1 ||
        EVP_DigestUpdate(ctx, ipad, 64) != 1 ||
        (al && EVP_DigestUpdate(ctx, a, al) != 1) ||
        (bl && EVP_DigestUpdate(ctx, b, bl) != 1) ||
        EVP_DigestFinal_ex(ctx, ih, &olen) != 1) {
        die("hmac_b2s inner");
    }
    if (EVP_DigestInit_ex(ctx, EVP_blake2s256(), NULL) != 1 ||
        EVP_DigestUpdate(ctx, opad, 64) != 1 ||
        EVP_DigestUpdate(ctx, ih, 32) != 1 ||
        EVP_DigestFinal_ex(ctx, out, &olen) != 1) {
        die("hmac_b2s outer");
    }
    EVP_MD_CTX_free(ctx);
}

static void kdf1(const uint8_t key[32], const uint8_t *in, size_t il, uint8_t t1[32]) {
    uint8_t t0[32], c1 = 1;
    hmac_b2s(key, in, il, NULL, 0, t0);
    hmac_b2s(t0, &c1, 1, NULL, 0, t1);
}

static void kdf2(const uint8_t key[32], const uint8_t *in, size_t il, uint8_t t1[32], uint8_t t2[32]) {
    uint8_t t0[32], c1 = 1, c2 = 2;
    hmac_b2s(key, in, il, NULL, 0, t0);
    hmac_b2s(t0, &c1, 1, NULL, 0, t1);
    hmac_b2s(t0, t1, 32, &c2, 1, t2);
}

static void kdf3(const uint8_t key[32], const uint8_t *in, size_t il,
                 uint8_t t1[32], uint8_t t2[32], uint8_t t3[32]) {
    uint8_t t0[32], c1 = 1, c2 = 2, c3 = 3;
    hmac_b2s(key, in, il, NULL, 0, t0);
    hmac_b2s(t0, &c1, 1, NULL, 0, t1);
    hmac_b2s(t0, t1, 32, &c2, 1, t2);
    hmac_b2s(t0, t2, 32, &c3, 1, t3);
}

static void x25519_pub(const uint8_t priv[32], uint8_t pub[32]) {
    EVP_PKEY *pk = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, 32);
    size_t len = 32;
    if (!pk || EVP_PKEY_get_raw_public_key(pk, pub, &len) != 1 || len != 32) die("x25519_pub");
    EVP_PKEY_free(pk);
}

static void x25519_dh(const uint8_t priv[32], const uint8_t pub[32], uint8_t out[32]) {
    EVP_PKEY *sk = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, 32);
    EVP_PKEY *pk = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, pub, 32);
    EVP_PKEY_CTX *ctx = sk ? EVP_PKEY_CTX_new(sk, NULL) : NULL;
    size_t len = 32;
    if (!sk || !pk || !ctx || EVP_PKEY_derive_init(ctx) != 1 ||
        EVP_PKEY_derive_set_peer(ctx, pk) != 1 ||
        EVP_PKEY_derive(ctx, out, &len) != 1 || len != 32) {
        die("x25519_dh");
    }
    EVP_PKEY_CTX_free(ctx);
    EVP_PKEY_free(pk);
    EVP_PKEY_free(sk);
}

static void aead_seal_once(const uint8_t key[32], const uint8_t nonce[12],
                           const uint8_t *aad, size_t al,
                           const uint8_t *pt, size_t pl, uint8_t *out) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int len = 0, flen = 0;
    if (!ctx || EVP_EncryptInit_ex(ctx, EVP_chacha20_poly1305(), NULL, key, nonce) != 1) die("seal init");
    if (al && EVP_EncryptUpdate(ctx, NULL, &len, aad, (int)al) != 1) die("seal aad");
    if (pl && EVP_EncryptUpdate(ctx, out, &len, pt, (int)pl) != 1) die("seal pt");
    if (EVP_EncryptFinal_ex(ctx, out + len, &flen) != 1) die("seal fin");
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, out + pl) != 1) die("seal tag");
    EVP_CIPHER_CTX_free(ctx);
}

static void aead_open_once(const uint8_t key[32], const uint8_t nonce[12],
                           const uint8_t *aad, size_t al,
                           const uint8_t *ct, size_t cl, uint8_t *out) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int len = 0, flen = 0;
    if (!ctx || EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), NULL, key, nonce) != 1) die("open init");
    if (al && EVP_DecryptUpdate(ctx, NULL, &len, aad, (int)al) != 1) die("open aad");
    if (cl && EVP_DecryptUpdate(ctx, out, &len, ct, (int)cl) != 1) die("open ct");
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16, (void *)(ct + cl)) != 1) die("open tag");
    if (EVP_DecryptFinal_ex(ctx, out + len, &flen) != 1) die("open fin");
    EVP_CIPHER_CTX_free(ctx);
}

static void handshake(uint8_t i_send[32], uint8_t r_recv[32], uint32_t *sender_r_out) {
    static const uint8_t si[32] = {
        0x40, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
        0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f,
    };
    static const uint8_t sr[32] = {
        0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f,
        0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x7b, 0x7c, 0x7d, 0x7e, 0x7f,
    };
    static const uint8_t ei[32] = {
        0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
        0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x5f,
    };
    static const uint8_t er[32] = {
        0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
        0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0x5f,
    };
    static const uint8_t psk[32] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    };
    static const char *CON = "Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s";
    static const char *ID = "WireGuard v1 zx2c4 Jason@zx2c4.com";
    static const char *LMAC = "mac1----";
    uint8_t si_pub[32], sr_pub[32], ei_pub[32], er_pub[32], zero[12] = {0};
    x25519_pub(si, si_pub);
    x25519_pub(sr, sr_pub);
    x25519_pub(ei, ei_pub);
    x25519_pub(er, er_pub);
    uint32_t sender_i = 0x11223344u, sender_r = 0x55667788u;
    uint8_t ts[12];
    store_be64(ts, TAI64_BASE + 1700000000ULL);
    store_be32(ts + 8, 123456789u);

    uint8_t init_ck[32], init_h[32], rmac_k[32], imac_k[32];
    b2s_hash2((const uint8_t *)CON, 37, NULL, 0, init_ck);
    b2s_hash2(init_ck, 32, (const uint8_t *)ID, 34, init_h);
    b2s_hash2((const uint8_t *)LMAC, 8, sr_pub, 32, rmac_k);
    b2s_hash2((const uint8_t *)LMAC, 8, si_pub, 32, imac_k);

    uint8_t cki[32], hi[32], k[32], dh[32], tmp[32], msg1[148] = {0};
    memcpy(cki, init_ck, 32);
    b2s_hash2(init_h, 32, sr_pub, 32, hi);
    kdf1(cki, ei_pub, 32, tmp); memcpy(cki, tmp, 32);
    b2s_hash2(hi, 32, ei_pub, 32, tmp); memcpy(hi, tmp, 32);
    x25519_dh(ei, sr_pub, dh);
    kdf2(cki, dh, 32, tmp, k); memcpy(cki, tmp, 32);
    aead_seal_once(k, zero, hi, 32, si_pub, 32, msg1 + 40);
    b2s_hash2(hi, 32, msg1 + 40, 48, tmp); memcpy(hi, tmp, 32);
    x25519_dh(si, sr_pub, dh);
    kdf2(cki, dh, 32, tmp, k); memcpy(cki, tmp, 32);
    aead_seal_once(k, zero, hi, 32, ts, 12, msg1 + 88);
    b2s_hash2(hi, 32, msg1 + 88, 28, tmp); memcpy(hi, tmp, 32);
    msg1[0] = 1;
    store_le32(msg1 + 4, sender_i);
    memcpy(msg1 + 8, ei_pub, 32);
    b2s_mac16(rmac_k, msg1, 116, msg1 + 116);

    uint8_t mchk[16], ckr[32], hr[32], dec_s[32], dec_t[12];
    b2s_mac16(rmac_k, msg1, 116, mchk);
    if (CRYPTO_memcmp(mchk, msg1 + 116, 16) != 0) die("mac1");
    memcpy(ckr, init_ck, 32);
    b2s_hash2(init_h, 32, sr_pub, 32, hr);
    kdf1(ckr, msg1 + 8, 32, tmp); memcpy(ckr, tmp, 32);
    b2s_hash2(hr, 32, msg1 + 8, 32, tmp); memcpy(hr, tmp, 32);
    x25519_dh(sr, msg1 + 8, dh);
    kdf2(ckr, dh, 32, tmp, k); memcpy(ckr, tmp, 32);
    aead_open_once(k, zero, hr, 32, msg1 + 40, 32, dec_s);
    if (CRYPTO_memcmp(dec_s, si_pub, 32) != 0) die("static");
    b2s_hash2(hr, 32, msg1 + 40, 48, tmp); memcpy(hr, tmp, 32);
    x25519_dh(sr, si_pub, dh);
    kdf2(ckr, dh, 32, tmp, k); memcpy(ckr, tmp, 32);
    aead_open_once(k, zero, hr, 32, msg1 + 88, 12, dec_t);
    b2s_hash2(hr, 32, msg1 + 88, 28, tmp); memcpy(hr, tmp, 32);

    uint8_t msg2[92] = {0}, tau[32], unused[32];
    kdf1(ckr, er_pub, 32, tmp); memcpy(ckr, tmp, 32);
    b2s_hash2(hr, 32, er_pub, 32, tmp); memcpy(hr, tmp, 32);
    x25519_dh(er, msg1 + 8, dh);
    kdf1(ckr, dh, 32, tmp); memcpy(ckr, tmp, 32);
    x25519_dh(er, si_pub, dh);
    kdf1(ckr, dh, 32, tmp); memcpy(ckr, tmp, 32);
    kdf3(ckr, psk, 32, tmp, tau, k); memcpy(ckr, tmp, 32);
    b2s_hash2(hr, 32, tau, 32, tmp); memcpy(hr, tmp, 32);
    aead_seal_once(k, zero, hr, 32, NULL, 0, msg2 + 44);
    msg2[0] = 2;
    store_le32(msg2 + 4, sender_r);
    store_le32(msg2 + 8, sender_i);
    memcpy(msg2 + 12, er_pub, 32);
    b2s_mac16(imac_k, msg2, 60, msg2 + 60);
    kdf2(ckr, NULL, 0, r_recv, unused);

    b2s_mac16(imac_k, msg2, 60, mchk);
    if (CRYPTO_memcmp(mchk, msg2 + 60, 16) != 0) die("mac2");
    kdf1(cki, msg2 + 12, 32, tmp); memcpy(cki, tmp, 32);
    b2s_hash2(hi, 32, msg2 + 12, 32, tmp); memcpy(hi, tmp, 32);
    x25519_dh(ei, msg2 + 12, dh);
    kdf1(cki, dh, 32, tmp); memcpy(cki, tmp, 32);
    x25519_dh(si, msg2 + 12, dh);
    kdf1(cki, dh, 32, tmp); memcpy(cki, tmp, 32);
    kdf3(cki, psk, 32, tmp, tau, k); memcpy(cki, tmp, 32);
    b2s_hash2(hi, 32, tau, 32, tmp); memcpy(hi, tmp, 32);
    aead_open_once(k, zero, hi, 32, msg2 + 44, 0, dec_t);
    kdf2(cki, NULL, 0, i_send, unused);
    *sender_r_out = sender_r;
}

int main(int argc, char **argv) {
    uint64_t num_packets = 100000;
    size_t pkt_size = 1420;
    if (argc >= 3 && strcmp(argv[1], "bench") == 0) {
        num_packets = strtoull(argv[2], NULL, 10);
        if (argc >= 4) pkt_size = (size_t)strtoull(argv[3], NULL, 10);
    }

    uint8_t i_send[32], r_recv[32];
    uint32_t sender_r = 0;
    handshake(i_send, r_recv, &sender_r);

    EVP_CIPHER_CTX *ectx = EVP_CIPHER_CTX_new();
    EVP_CIPHER_CTX *dctx = EVP_CIPHER_CTX_new();
    const EVP_CIPHER *cipher = EVP_chacha20_poly1305();
    if (!ectx || !dctx || !cipher ||
        EVP_EncryptInit_ex(ectx, cipher, NULL, i_send, NULL) != 1 ||
        EVP_DecryptInit_ex(dctx, cipher, NULL, r_recv, NULL) != 1) {
        die("ctx init");
    }

    uint8_t *plain = malloc(pkt_size ? pkt_size : 1);
    uint8_t *wire = malloc(pkt_size + 32);
    uint8_t *out = malloc(pkt_size ? pkt_size : 1);
    for (size_t j = 0; j < pkt_size; j++) plain[j] = (uint8_t)((j * 31 + 7) & 0xff);

    replay_filter rf;
    memset(&rf, 0, sizeof(rf));
    uint8_t nonce[12] = {0};
    uint64_t acc = 0;

    for (uint64_t i = 0; i < num_packets; i++) {
        if (pkt_size >= 4) store_le32(plain, (uint32_t)i);
        wire[0] = 4; wire[1] = 0; wire[2] = 0; wire[3] = 0;
        store_le32(wire + 4, sender_r);
        store_le64(wire + 8, i);
        store_le64(nonce + 4, i);
        int len = 0, flen = 0;
        if (EVP_EncryptInit_ex(ectx, NULL, NULL, NULL, nonce) != 1) die("enc iv");
        if (pkt_size && EVP_EncryptUpdate(ectx, wire + 16, &len, plain, (int)pkt_size) != 1) die("enc up");
        if (EVP_EncryptFinal_ex(ectx, wire + 16 + len, &flen) != 1) die("enc fin");
        if (EVP_CIPHER_CTX_ctrl(ectx, EVP_CTRL_AEAD_GET_TAG, 16, wire + 16 + pkt_size) != 1) die("enc tag");

        if (wire[0] != 4 || wire[1] != 0 || wire[2] != 0 || wire[3] != 0) die("hdr");
        if (load_le32(wire + 4) != sender_r) die("idx");
        uint64_t ctr = load_le64(wire + 8);
        if (!replay_check(&rf, ctr)) die("replay");
        if (EVP_DecryptInit_ex(dctx, NULL, NULL, NULL, nonce) != 1) die("dec iv");
        if (pkt_size && EVP_DecryptUpdate(dctx, out, &len, wire + 16, (int)pkt_size) != 1) die("dec up");
        if (EVP_CIPHER_CTX_ctrl(dctx, EVP_CTRL_AEAD_SET_TAG, 16, wire + 16 + pkt_size) != 1) die("dec set tag");
        if (EVP_DecryptFinal_ex(dctx, out + len, &flen) != 1) die("dec fin");
        replay_update(&rf, ctr);

        uint64_t pw = (pkt_size >= 8) ? load_le64(out) : (uint64_t)pkt_size;
        uint64_t tw = load_le64(wire + 16 + pkt_size);
        uint64_t x = acc ^ pw ^ rotl64(tw, 17);
        acc = x * 0x9e3779b97f4a7c15ULL + 0x517cc1b727220a95ULL;
    }

    printf("ok packets=%llu size=%zu key=%016llx digest=%016llx\n",
           (unsigned long long)num_packets, pkt_size,
           (unsigned long long)load_be64(i_send), (unsigned long long)acc);

    free(plain);
    free(wire);
    free(out);
    EVP_CIPHER_CTX_free(ectx);
    EVP_CIPHER_CTX_free(dctx);
    return 0;
}