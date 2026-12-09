/* The chip decoder against the guide's worked examples (TigerTag-RFID-Guide
 * section 4), an OpenSpool chip and a signature made here with a test key. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include "tigertag.h"

static int s_failed;

#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);                                                      \
            s_failed++;                                                                                                \
        }                                                                                                              \
    } while (0)

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static void put24(uint8_t *p, uint32_t v)
{
    p[0] = v >> 16;
    p[1] = v >> 8;
    p[2] = v;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = v >> 8;
    p[1] = v;
}

/* Section 4: Rosa3D red PLA, a standard TigerTag. */
static void rosa3d(uint8_t u[144])
{
    memset(u, 0, 144);
    put32(u + 0, 0x5BF59264);
    put32(u + 4, 0xFFFFFFFF);
    put16(u + 8, 0x954B);
    u[10] = 0x68;
    u[11] = 0x00;
    u[12] = 0x8E;
    u[13] = 0x38;
    put16(u + 14, 19961); /* the guide's table writes 0x4E19, which is 19993: the id is the database's */
    put32(u + 16, 0xFF0000FF);
    put24(u + 20, 1000);
    u[23] = 0x15;
    put16(u + 24, 195);
    put16(u + 26, 230);
    u[28] = 50;
    u[29] = 5;
    u[30] = 50;
    u[31] = 60;
    put32(u + 32, 0x2F7A0A5C);
    u[39] = 0x12;
    put16(u + 44, 230);
    memcpy(u + 48, "Starter Red", 11);
    put24(u + 76, 1000);
}

static void test_tigertag(void)
{
    const uint8_t uid[7] = {0x04, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6};
    uint8_t u[144];
    rosa3d(u);
    spool_info_t s;
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.format == SPOOL_TIGERTAG);
    CHECK(s.signature == SIG_NONE);
    CHECK(!s.resin);
    CHECK(!strcmp(s.material, "PLA"));
    CHECK(!strcmp(s.brand, "Rosa3D"));
    CHECK(!strcmp(s.aspect, "Basic"));
    CHECK(!strcmp(s.diameter, "1.75"));
    CHECK(s.colors == 1 && s.color[0] == 0xFF0000);
    CHECK(s.amount == 1000 && s.left == 1000 && !strcmp(s.unit, "g"));
    CHECK(s.nozzle_min == 195 && s.nozzle_max == 230);
    CHECK(s.bed_min == 50 && s.bed_max == 60);
    CHECK(s.dry_temp == 50 && s.dry_hours == 5);
    CHECK(s.td10 == 230);
    CHECK(s.tag_index == 1 && s.tag_count == 2);
    CHECK(s.made == 0x2F7A0A5C);
    CHECK(!strcmp(s.message, "Starter Red"));
    printf("tigertag: %s %s %s %s, %d %s, %d-%d C\n", s.brand, s.material, s.aspect, s.diameter, s.amount, s.unit,
           s.nozzle_min, s.nozzle_max);

    /* A message filling the 28 bytes, ending inside a two-byte character. */
    memset(u + 48, 'a', 27);
    u[48 + 27] = 0xC3;
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(strlen(s.message) == 27);

    /* Section 4.1: TigerTag+, kilograms, a second colour. */
    rosa3d(u);
    put32(u + 0, 0xBC0FCB97);
    put32(u + 4, 10);
    put16(u + 14, 50604); /* Polymaker in database/id_brand.json; the guide's 50652 is an older id */
    put24(u + 20, 1);
    u[23] = 0x23;
    put24(u + 36, 0x123456);
    put24(u + 76, 0);
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.format == SPOOL_TIGERTAG_PLUS);
    CHECK(!strcmp(s.brand, "Polymaker"));
    CHECK(!strcmp(s.unit, "kg") && s.amount == 1);
    CHECK(s.left == -1); /* written before the field: unknown */
    CHECK(s.colors == 2 && s.color[1] == 0x123456);

    /* A signature that does not match the key: an altered chip. */
    memset(u + 80, 0x5A, 64);
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.signature == SIG_INVALID);

    /* Resin: no diameter, no bed or drying. */
    rosa3d(u);
    u[12] = 0xAD;
    u[13] = 15;
    u[23] = 0x30;
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.resin && !s.diameter[0] && s.bed_max == 0 && !strcmp(s.unit, "ml"));

    /* TigerTag Init and an empty chip. */
    memset(u, 0, sizeof u);
    put32(u, 0x6C41A2E1);
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.format == SPOOL_BLANK);
    memset(u, 0, sizeof u);
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.format == SPOOL_BLANK);
    memset(u, 0x42, sizeof u);
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.format == SPOOL_UNKNOWN);
}

/* A signature made with a key of our own, checked both ways the guide reads. */
static void test_signature(void)
{
    const uint8_t uid[7] = {0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    uint8_t u[144];
    rosa3d(u);
    put32(u + 0, 0xBC0FCB97);
    put32(u + 4, 10);

    EVP_PKEY *key = EVP_EC_gen("P-256");
    CHECK(key != NULL);
    BIO *b = BIO_new(BIO_s_mem());
    PEM_write_bio_PUBKEY(b, key);
    char pem[512] = {0};
    BIO_read(b, pem, sizeof pem - 1);
    BIO_free(b);

    uint8_t msg[15], digest[32], twice[32];
    memcpy(msg, uid, 7);
    memcpy(msg + 7, u, 8);
    unsigned int dl;
    EVP_Digest(msg, sizeof msg, digest, &dl, EVP_sha256(), NULL);
    EVP_Digest(digest, sizeof digest, twice, &dl, EVP_sha256(), NULL);

    const uint8_t *which[2] = {digest, twice};
    for (int round = 0; round < 2; round++)
    {
        EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(key, NULL);
        unsigned char der[80];
        size_t der_len = sizeof der;
        EVP_PKEY_sign_init(ctx);
        CHECK(EVP_PKEY_sign(ctx, der, &der_len, which[round], 32) == 1);
        EVP_PKEY_CTX_free(ctx);
        const unsigned char *pd = der;
        ECDSA_SIG *es = d2i_ECDSA_SIG(NULL, &pd, (long)der_len);
        const BIGNUM *r, *s;
        ECDSA_SIG_get0(es, &r, &s);
        BN_bn2binpad(r, u + 80, 32);
        BN_bn2binpad(s, u + 112, 32);
        ECDSA_SIG_free(es);
        CHECK(tigertag_signature(pem, uid, 7, u) == SIG_VALID);
        u[5] ^= 1; /* another product id: no longer what was signed */
        CHECK(tigertag_signature(pem, uid, 7, u) == SIG_INVALID);
        u[5] ^= 1;
    }
    memset(u + 80, 0, 64);
    CHECK(tigertag_signature(pem, uid, 7, u) == SIG_NONE);
    EVP_PKEY_free(key);
}

static void test_openspool(void)
{
    const char *json = "{\"protocol\":\"openspool\",\"version\":\"1.0\",\"type\":\"PETG\",\"color_hex\":\"#1E90FF\","
                       "\"brand\":\"Generic\",\"min_temp\":\"230\",\"max_temp\":250,\"weight\":1000}";
    const size_t jl = strlen(json);
    uint8_t u[512];
    memset(u, 0, sizeof u);
    size_t i = 0;
    const size_t rec = 3 + 16 + jl; /* short record: header, type length, payload length */
    u[i++] = 0x01; /* a lock control TLV first, to be skipped */
    u[i++] = 0x03;
    u[i++] = 0xA0;
    u[i++] = 0x10;
    u[i++] = 0x44;
    u[i++] = 0x03;
    u[i++] = (uint8_t)rec;
    u[i++] = 0xD2; /* MB ME SR, MIME */
    u[i++] = 16;
    u[i++] = (uint8_t)jl;
    memcpy(u + i, "application/json", 16);
    i += 16;
    memcpy(u + i, json, jl);
    i += jl;
    u[i++] = 0xFE;
    const uint8_t uid[7] = {4, 1, 2, 3, 4, 5, 6};
    spool_info_t s;
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.format == SPOOL_OPENSPOOL);
    CHECK(!strcmp(s.material, "PETG") && !strcmp(s.brand, "Generic"));
    CHECK(s.color[0] == 0x1E90FF && s.colors == 1);
    CHECK(s.nozzle_min == 230 && s.nozzle_max == 250);
    CHECK(s.amount == 1000 && !strcmp(s.unit, "g"));
    printf("openspool: %s %s #%06X %d-%d C\n", s.brand, s.material, (unsigned)s.color[0], s.nozzle_min,
           s.nozzle_max);

    /* An empty NDEF message is a blank chip. */
    memset(u, 0, sizeof u);
    u[0] = 0x03;
    u[1] = 0x00;
    u[2] = 0xFE;
    spool_decode(uid, 7, u, sizeof u, &s);
    CHECK(s.format == SPOOL_BLANK);
}

int main(void)
{
    test_tigertag();
    test_signature();
    test_openspool();
    printf("%s\n", s_failed ? "FAILED" : "all passed");
    return s_failed ? 1 : 0;
}
