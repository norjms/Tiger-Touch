#pragma once

/* What a filament chip says, read from a TigerTag (the open format of
 * TigerTag-RFID-Guide, also on TigerTag+ and resin chips) or an OpenSpool chip
 * (NDEF, a JSON record). Decoding only: no network, no writing. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct
{
    uint32_t id;
    const char *name;
} tt_id_name_t;

/* The reference tables, generated into tigertag_ids.c. Sorted by id. */
extern const tt_id_name_t TT_MATERIALS[], TT_BRANDS[], TT_ASPECTS[], TT_UNITS[], TT_DIAMETERS[], TT_KEYS[];
extern const int TT_MATERIALS_COUNT, TT_BRANDS_COUNT, TT_ASPECTS_COUNT, TT_UNITS_COUNT, TT_DIAMETERS_COUNT,
    TT_KEYS_COUNT;

/* NULL when the id is not in the table. */
const char *tt_lookup(const tt_id_name_t *t, int n, uint32_t id);

typedef enum
{
    SPOOL_UNKNOWN = 0, /* a chip, but no format this reader knows */
    SPOOL_BLANK,       /* an empty chip or a TigerTag Init: nothing written yet */
    SPOOL_TIGERTAG,
    SPOOL_TIGERTAG_PLUS,
    SPOOL_OPENSPOOL,
} spool_format_t;

typedef enum
{
    SIG_NONE = 0, /* no signature on the chip */
    SIG_VALID,    /* TigerTag+ Certified: signed by the brand it names */
    SIG_INVALID,  /* a signature that does not match: a copied or altered chip */
} spool_sig_t;

typedef struct
{
    spool_format_t format;
    spool_sig_t signature;
    uint8_t uid[10];
    int uid_len;
    bool resin;
    char brand[32];    /* "" when unknown */
    char material[24]; /* "PLA", "PETG HF"... "" when unknown */
    char aspect[24];   /* "Matt", "Silk"... "" when none */
    int colors;        /* 1..3 */
    uint32_t color[3]; /* 0xRRGGBB */
    char diameter[8];  /* "1.75", "" when unknown or a resin */
    int amount;        /* as made, in `unit`; 0 when unknown */
    int left;          /* remaining, in `unit`; -1 when unknown */
    char unit[8];      /* "g", "kg", "ml"... */
    int nozzle_min, nozzle_max; /* filament: nozzle, resin: working temperature, 0 when unknown */
    int bed_min, bed_max;       /* filament only */
    int dry_temp, dry_hours;    /* filament only */
    int td10;                   /* HueForge TD x 10, 0 when unknown */
    int tag_index, tag_count;   /* 0 when unknown */
    uint32_t made;              /* seconds since 2000-01-01 UTC, 0 when unknown */
    char message[32];           /* the chip's free text, UTF-8 */
} spool_info_t;

/* A TigerTag NTAG21x: `uid` the chip's 7-byte UID, `user` pages 0x04..0x27
 * (144 bytes). true when it is one of the TigerTag formats (blank included). */
bool tigertag_parse(const uint8_t *uid, int uid_len, const uint8_t user[144], spool_info_t *out);

/* Section 3 of the guide: the signature in pages 0x18..0x27 checked with the
 * public key `pem` (NULL: none known). */
spool_sig_t tigertag_signature(const char *pem, const uint8_t *uid, int uid_len, const uint8_t user[144]);

/* An NFC Forum Type 2 chip's user memory from page 0x04 on, `n` bytes: finds the
 * NDEF message and an OpenSpool JSON record in it. */
bool openspool_parse(const uint8_t *uid, int uid_len, const uint8_t *user, size_t n, spool_info_t *out);

/* Either, from a chip's user memory: TigerTag first, then OpenSpool; an empty
 * chip is SPOOL_BLANK, anything else SPOOL_UNKNOWN. Always fills `out`. */
void spool_decode(const uint8_t *uid, int uid_len, const uint8_t *user, size_t n, spool_info_t *out);
