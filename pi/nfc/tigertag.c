/* Decodes a filament chip: TigerTag (TigerTag-RFID-Guide, sections 2 and 3) and
 * OpenSpool (an NDEF JSON record). Nothing here talks to a reader. */
#include "tigertag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bn.h>
#include <openssl/bio.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include "cJSON.h"

#define ID_TIGERTAG 0x5BF59264u
#define ID_TIGERTAG_PLUS 0xBC0FCB97u
#define ID_TIGERTAG_INIT 0x6C41A2E1u
#define TYPE_RESIN 0xADu

const char *tt_lookup(const tt_id_name_t *t, int n, uint32_t id)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        if (t[mid].id == id)
        {
            return t[mid].name;
        }
        if (t[mid].id < id)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid - 1;
        }
    }
    return NULL;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t be24(const uint8_t *p)
{
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

static uint32_t be16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

static void copy_name(char *out, size_t n, const char *s)
{
    snprintf(out, n, "%s", s ? s : "");
}

static bool all_bytes(const uint8_t *p, size_t n, uint8_t v)
{
    for (size_t i = 0; i < n; i++)
    {
        if (p[i] != v)
        {
            return false;
        }
    }
    return true;
}

/* The free text: UTF-8 up to the first NUL, never cut inside a character. */
static void copy_text(char *out, size_t n, const uint8_t *p, size_t len)
{
    size_t k = 0;
    while (k < len && p[k] && k + 1 < n)
    {
        k++;
    }
    size_t j = k;
    while (j > 0 && (p[j - 1] & 0xC0) == 0x80)
    {
        j--;
    }
    if (j > 0 && (p[j - 1] & 0x80))
    {
        const uint8_t lead = p[j - 1];
        const size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
        if (k - (j - 1) != need)
        {
            k = j - 1; /* the last character is incomplete: leave it out */
        }
    }
    memcpy(out, p, k);
    out[k] = '\0';
}

/* Section 3: ECDSA-P256 over the SHA-256 of UID + page 4 + page 5, the key in
 * id_version.json for the chip's ID TigerTag. The guide's sample code hashes
 * that digest once more before signing, so both readings are accepted. */
spool_sig_t tigertag_signature(const char *pem, const uint8_t *uid, int uid_len, const uint8_t user[144])
{
    const uint8_t *sig = user + 80;
    if (all_bytes(sig, 64, 0x00) || all_bytes(sig, 64, 0xFF))
    {
        return SIG_NONE;
    }
    if (!pem || uid_len != 7)
    {
        return SIG_INVALID;
    }
    spool_sig_t result = SIG_INVALID;
    BIO *bio = BIO_new_mem_buf(pem, -1);
    EVP_PKEY *key = bio ? PEM_read_bio_PUBKEY(bio, NULL, NULL, NULL) : NULL;
    ECDSA_SIG *es = ECDSA_SIG_new();
    unsigned char *der = NULL;
    int der_len = 0;
    if (key && es)
    {
        BIGNUM *r = BN_bin2bn(sig, 32, NULL), *s = BN_bin2bn(sig + 32, 32, NULL);
        if (r && s && ECDSA_SIG_set0(es, r, s))
        {
            der_len = i2d_ECDSA_SIG(es, &der);
        }
        else
        {
            BN_free(r);
            BN_free(s);
        }
    }
    if (der_len > 0)
    {
        uint8_t msg[15], once[32], twice[32];
        memcpy(msg, uid, 7);
        memcpy(msg + 7, user, 8);
        unsigned int dl = 0;
        EVP_Digest(msg, sizeof msg, once, &dl, EVP_sha256(), NULL);
        EVP_Digest(once, sizeof once, twice, &dl, EVP_sha256(), NULL);
        const uint8_t *digests[2] = {once, twice};
        for (int i = 0; i < 2 && result != SIG_VALID; i++)
        {
            EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(key, NULL);
            if (ctx && EVP_PKEY_verify_init(ctx) == 1 &&
                EVP_PKEY_verify(ctx, der, (size_t)der_len, digests[i], 32) == 1)
            {
                result = SIG_VALID;
            }
            EVP_PKEY_CTX_free(ctx);
        }
    }
    OPENSSL_free(der);
    ECDSA_SIG_free(es);
    EVP_PKEY_free(key);
    BIO_free(bio);
    return result;
}

static void start(spool_info_t *out, const uint8_t *uid, int uid_len)
{
    memset(out, 0, sizeof *out);
    out->left = -1;
    if (uid && uid_len > 0)
    {
        out->uid_len = uid_len > (int)sizeof out->uid ? (int)sizeof out->uid : uid_len;
        memcpy(out->uid, uid, (size_t)out->uid_len);
    }
}

bool tigertag_parse(const uint8_t *uid, int uid_len, const uint8_t user[144], spool_info_t *out)
{
    start(out, uid, uid_len);
    const uint32_t version = be32(user);
    if (version == ID_TIGERTAG_INIT)
    {
        out->format = SPOOL_BLANK;
        return true;
    }
    if (version != ID_TIGERTAG && version != ID_TIGERTAG_PLUS)
    {
        return false;
    }
    const uint32_t product = be32(user + 4);
    out->format = (version == ID_TIGERTAG_PLUS || product != 0xFFFFFFFFu) ? SPOOL_TIGERTAG_PLUS : SPOOL_TIGERTAG;
    out->resin = user[12] == TYPE_RESIN;
    copy_name(out->material, sizeof out->material, tt_lookup(TT_MATERIALS, TT_MATERIALS_COUNT, be16(user + 8)));
    copy_name(out->brand, sizeof out->brand, tt_lookup(TT_BRANDS, TT_BRANDS_COUNT, be16(user + 14)));
    const char *a1 = user[10] ? tt_lookup(TT_ASPECTS, TT_ASPECTS_COUNT, user[10]) : NULL;
    const char *a2 = user[11] ? tt_lookup(TT_ASPECTS, TT_ASPECTS_COUNT, user[11]) : NULL;
    if (a1 && (!strcmp(a1, "-") || !strcmp(a1, "None")))
    {
        a1 = NULL;
    }
    if (a2 && (!strcmp(a2, "-") || !strcmp(a2, "None")))
    {
        a2 = NULL;
    }
    if (a1 && a2)
    {
        snprintf(out->aspect, sizeof out->aspect, "%s %s", a1, a2);
    }
    else
    {
        copy_name(out->aspect, sizeof out->aspect, a1 ? a1 : a2);
    }
    out->colors = 1;
    out->color[0] = be32(user + 16) >> 8; /* RGBA: alpha dropped */
    if (!out->resin)
    {
        copy_name(out->diameter, sizeof out->diameter, tt_lookup(TT_DIAMETERS, TT_DIAMETERS_COUNT, user[13]));
        const uint32_t c2 = be24(user + 36), c3 = be24(user + 40);
        if (c2 || c3)
        {
            out->color[out->colors++] = c2;
        }
        if (c3)
        {
            out->color[out->colors++] = c3;
        }
        out->bed_min = user[30];
        out->bed_max = user[31];
        out->dry_temp = user[28];
        out->dry_hours = user[29];
        const uint32_t td = be16(user + 44);
        out->td10 = td >= 1 && td <= 1000 ? (int)td : 0;
    }
    out->amount = (int)be24(user + 20);
    copy_name(out->unit, sizeof out->unit, tt_lookup(TT_UNITS, TT_UNITS_COUNT, user[23]));
    out->nozzle_min = (int)be16(user + 24);
    out->nozzle_max = (int)be16(user + 26);
    out->made = be32(user + 32);
    out->tag_index = user[39] >> 4;
    out->tag_count = user[39] & 0x0F;
    copy_text(out->message, sizeof out->message, user + 48, 28);
    /* A chip written before the field existed holds zeros: the quantity left is
     * then unknown, not nothing. */
    const uint32_t left = be24(user + 76);
    out->left = (left || !out->amount) ? (int)left : -1;
    if (!out->unit[0])
    {
        out->amount = 0;
        out->left = -1;
    }
    out->signature = tigertag_signature(tt_lookup(TT_KEYS, TT_KEYS_COUNT, version), uid, uid_len, user);
    return true;
}

/* ---- OpenSpool ---------------------------------------------------------------- */

static int json_int(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsNumber(v))
    {
        return (int)v->valuedouble;
    }
    if (cJSON_IsString(v) && v->valuestring)
    {
        return atoi(v->valuestring);
    }
    return 0;
}

static const char *json_str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool hex_color(const char *s, uint32_t *out)
{
    if (!s)
    {
        return false;
    }
    if (*s == '#')
    {
        s++;
    }
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 16);
    size_t len = (size_t)(end - s);
    if (len != 6 && len != 8)
    {
        return false;
    }
    *out = (uint32_t)(len == 8 ? v >> 8 : v) & 0xFFFFFF;
    return true;
}

static bool openspool_json(const char *text, size_t len, spool_info_t *out)
{
    cJSON *o = cJSON_ParseWithLength(text, len);
    if (!o)
    {
        return false;
    }
    const char *proto = json_str(o, "protocol");
    bool ok = proto && !strcmp(proto, "openspool");
    if (ok)
    {
        out->format = SPOOL_OPENSPOOL;
        copy_name(out->brand, sizeof out->brand, json_str(o, "brand"));
        const char *type = json_str(o, "type"), *sub = json_str(o, "subtype");
        if (type && sub && sub[0] && strcmp(sub, "Basic"))
        {
            snprintf(out->material, sizeof out->material, "%s %s", type, sub);
        }
        else
        {
            copy_name(out->material, sizeof out->material, type);
        }
        out->colors = 0;
        uint32_t c;
        if (hex_color(json_str(o, "color_hex"), &c))
        {
            out->color[out->colors++] = c;
        }
        const cJSON *more = cJSON_GetObjectItemCaseSensitive(o, "additional_color_hexes");
        const cJSON *it;
        cJSON_ArrayForEach(it, more)
        {
            if (out->colors < 3 && cJSON_IsString(it) && hex_color(it->valuestring, &c))
            {
                out->color[out->colors++] = c;
            }
        }
        if (!out->colors)
        {
            out->colors = 1;
            out->color[0] = 0x808080;
        }
        out->nozzle_min = json_int(o, "min_temp");
        out->nozzle_max = json_int(o, "max_temp");
        out->bed_min = json_int(o, "bed_min_temp");
        out->bed_max = json_int(o, "bed_max_temp");
        const char *d = json_str(o, "diameter");
        if (d)
        {
            copy_name(out->diameter, sizeof out->diameter, d);
        }
        else if (json_int(o, "diameter"))
        {
            const cJSON *dv = cJSON_GetObjectItemCaseSensitive(o, "diameter");
            snprintf(out->diameter, sizeof out->diameter, "%.2f", dv->valuedouble);
        }
        const int weight = json_int(o, "weight");
        if (weight > 0)
        {
            out->amount = weight;
            copy_name(out->unit, sizeof out->unit, "g");
        }
    }
    cJSON_Delete(o);
    return ok;
}

bool openspool_parse(const uint8_t *uid, int uid_len, const uint8_t *user, size_t n, spool_info_t *out)
{
    start(out, uid, uid_len);
    /* Type 2 TLVs: 0x03 is the NDEF message, 0x00 padding, 0xFE the end. */
    size_t i = 0;
    while (i < n)
    {
        uint8_t t = user[i++];
        if (t == 0x00)
        {
            continue;
        }
        if (t == 0xFE || i >= n)
        {
            return false;
        }
        size_t len = user[i++];
        if (len == 0xFF)
        {
            if (i + 2 > n)
            {
                return false;
            }
            len = be16(user + i);
            i += 2;
        }
        if (t != 0x03)
        {
            i += len;
            continue;
        }
        if (i + len > n)
        {
            return false;
        }
        /* NDEF records: header, type length, payload length (1 or 4 bytes),
         * id length, type, id, payload. */
        size_t r = i, end = i + len;
        while (r + 3 <= end)
        {
            const uint8_t hdr = user[r++];
            const size_t tlen = user[r++];
            size_t plen;
            if (hdr & 0x10)
            {
                plen = user[r++];
            }
            else
            {
                if (r + 4 > end)
                {
                    return false;
                }
                plen = be32(user + r);
                r += 4;
            }
            const size_t idlen = (hdr & 0x08) ? user[r++] : 0;
            if (r + tlen + idlen + plen > end)
            {
                return false;
            }
            const char *type = (const char *)user + r;
            const char *payload = type + tlen + idlen;
            const bool mime_json = (hdr & 0x07) == 0x02 && tlen == 16 && !memcmp(type, "application/json", 16);
            if (mime_json && openspool_json(payload, plen, out))
            {
                return true;
            }
            r += tlen + idlen + plen;
            if (hdr & 0x40)
            {
                break; /* message end */
            }
        }
        return false;
    }
    return false;
}

void spool_decode(const uint8_t *uid, int uid_len, const uint8_t *user, size_t n, spool_info_t *out)
{
    if (n >= 144 && tigertag_parse(uid, uid_len, user, out))
    {
        return;
    }
    if (openspool_parse(uid, uid_len, user, n, out))
    {
        return;
    }
    start(out, uid, uid_len);
    /* Nothing written: zeros, the erased 0xFF, or an empty NDEF message (03 00 FE). */
    size_t look = n < 144 ? n : 144;
    bool empty = all_bytes(user, look, 0x00) || all_bytes(user, look, 0xFF) ||
                 (look >= 3 && user[0] == 0x03 && user[1] == 0x00 && user[2] == 0xFE);
    out->format = empty ? SPOOL_BLANK : SPOOL_UNKNOWN;
}
