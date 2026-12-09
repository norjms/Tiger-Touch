#include "nfc_usb.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "spool_card.h"
#include "tigertag.h"
#include "tt_conf.h"

#ifdef TT_NFC_PCSC
#include <PCSC/winscard.h>
#include <PCSC/wintypes.h>
#endif
#ifdef TT_NFC_LIBNFC
#include <nfc/nfc.h>
#endif

static const char *TAG = "nfc";

/* An NTAG216 holds 888 bytes; nothing this reads is longer. */
#define USER_MAX 888
#define PAGE_FIRST 4

static void found(const uint8_t *uid, int uid_len, const uint8_t *user, size_t n)
{
    spool_info_t s;
    spool_decode(uid, uid_len, user, n, &s);
    char hex[32] = "";
    for (int i = 0; i < uid_len && i < 10; i++)
    {
        snprintf(hex + 2 * i, sizeof hex - 2 * i, "%02X", uid[i]);
    }
    ESP_LOGI(TAG, "chip %s, %u bytes read", hex, (unsigned)n);
    spool_card_show(&s);
}

/* The Capability Container in page 3 gives the size of the data area. A chip
 * without one (or with a size below a TigerTag's) is read for 144 bytes. */
static size_t user_size(const uint8_t page3[4])
{
    size_t n = 144;
    if (page3[0] == 0xE1 && page3[2] * 8u > n)
    {
        n = page3[2] * 8u;
    }
    return n > USER_MAX ? USER_MAX : n;
}

/* ---- PC/SC ---------------------------------------------------------------- */
#ifdef TT_NFC_PCSC

static SCARDCONTEXT s_ctx;
static bool s_ctx_ok;

/* One APDU; the data without SW1 SW2, or -1 when the reader says no. */
static int apdu(SCARDHANDLE card, DWORD proto, const uint8_t *cmd, DWORD cmd_len, uint8_t *rx, DWORD rx_max)
{
    uint8_t buf[260];
    DWORD len = sizeof buf;
    const SCARD_IO_REQUEST *pci = proto == SCARD_PROTOCOL_T0 ? SCARD_PCI_T0 : SCARD_PCI_T1;
    if (SCardTransmit(card, pci, cmd, cmd_len, NULL, buf, &len) != SCARD_S_SUCCESS || len < 2)
    {
        return -1;
    }
    if (buf[len - 2] != 0x90 || buf[len - 1] != 0x00)
    {
        return -1;
    }
    len -= 2;
    if (len > rx_max)
    {
        len = rx_max;
    }
    memcpy(rx, buf, len);
    return (int)len;
}

/* Reads 16 bytes (4 pages) from `page` through the PC/SC storage-card command
 * (PC/SC part 3), which the ACR122U and most CCID NFC readers support. */
static bool read16(SCARDHANDLE card, DWORD proto, int page, uint8_t out[16])
{
    const uint8_t cmd[] = {0xFF, 0xB0, 0x00, (uint8_t)page, 0x10};
    return apdu(card, proto, cmd, sizeof cmd, out, 16) == 16;
}

static void pcsc_read(const char *reader)
{
    SCARDHANDLE card;
    DWORD proto;
    if (SCardConnect(s_ctx, reader, SCARD_SHARE_SHARED, SCARD_PROTOCOL_T0 | SCARD_PROTOCOL_T1, &card, &proto) !=
        SCARD_S_SUCCESS)
    {
        ESP_LOGW(TAG, "%s: could not open the chip", reader);
        return;
    }
    static const uint8_t get_uid[] = {0xFF, 0xCA, 0x00, 0x00, 0x00};
    uint8_t uid[10];
    int uid_len = apdu(card, proto, get_uid, sizeof get_uid, uid, sizeof uid);
    uint8_t cc[16];
    if (uid_len <= 0 || !read16(card, proto, 3, cc))
    {
        ESP_LOGW(TAG, "%s: not a chip this can read (NFC Forum type 2 only)", reader);
        SCardDisconnect(card, SCARD_LEAVE_CARD);
        return;
    }
    static uint8_t user[USER_MAX];
    size_t want = user_size(cc), got = 0;
    memset(user, 0, sizeof user);
    while (got < want)
    {
        uint8_t b[16];
        if (!read16(card, proto, PAGE_FIRST + (int)(got / 4), b))
        {
            break; /* past the end of a smaller chip: keep what was read */
        }
        size_t take = want - got < 16 ? want - got : 16;
        memcpy(user + got, b, take);
        got += take;
    }
    SCardDisconnect(card, SCARD_LEAVE_CARD);
    if (got == 0)
    {
        ESP_LOGW(TAG, "%s: the chip moved away before it was read", reader);
        return;
    }
    found(uid, uid_len, user, got);
}

/* true when a reader was there (and has since gone, or the list changed). */
static bool pcsc_session(void)
{
    static bool said_no_service;
    if (!s_ctx_ok)
    {
        LONG rv = SCardEstablishContext(SCARD_SCOPE_SYSTEM, NULL, NULL, &s_ctx);
        if (rv != SCARD_S_SUCCESS)
        {
            if (!said_no_service)
            {
                ESP_LOGW(TAG, "PC/SC: pcscd is not running (%s)", pcsc_stringify_error(rv));
                said_no_service = true;
            }
            return false;
        }
        s_ctx_ok = true;
        said_no_service = false;
    }
    DWORD len = 0;
    LONG rv = SCardListReaders(s_ctx, NULL, NULL, &len);
    if (rv == SCARD_E_NO_SERVICE || rv == SCARD_E_SERVICE_STOPPED || rv == SCARD_E_INVALID_HANDLE)
    {
        SCardReleaseContext(s_ctx);
        s_ctx_ok = false;
        return false;
    }
    if (rv != SCARD_S_SUCCESS || len < 2)
    {
        return false; /* no reader plugged in */
    }
    char *names = calloc(1, len);
    if (!names || SCardListReaders(s_ctx, NULL, names, &len) != SCARD_S_SUCCESS)
    {
        free(names);
        return false;
    }
    SCARD_READERSTATE st[9];
    int n = 0;
    for (char *p = names; *p && n < 8; p += strlen(p) + 1)
    {
        memset(&st[n], 0, sizeof st[n]);
        st[n].szReader = p;
        st[n].dwCurrentState = SCARD_STATE_UNAWARE;
        n++;
    }
    /* Name the readers once, not every time the list is read again. */
    static char said[512];
    size_t names_len = len < sizeof said ? len : sizeof said - 1;
    if (memcmp(said, names, names_len) || said[names_len])
    {
        for (int i = 0; i < n; i++)
        {
            ESP_LOGI(TAG, "PC/SC reader: %s", st[i].szReader);
        }
        memset(said, 0, sizeof said);
        memcpy(said, names, names_len);
    }
    /* The PnP entry wakes the wait when a reader is plugged in or out. Its
     * count (the high word) is pcscd's own: pcscd 2.3 on Debian 13 says 2 with
     * one reader plugged in. So the first answer only tells what the count is,
     * and the wait then lasts until it changes. */
    memset(&st[n], 0, sizeof st[n]);
    st[n].szReader = "\\\\?PnP?\\Notification";
    st[n].dwCurrentState = SCARD_STATE_UNAWARE;
    bool pnp_known = false;
    for (;;)
    {
        rv = SCardGetStatusChange(s_ctx, 5000, st, (DWORD)n + 1);
        if (rv == SCARD_E_TIMEOUT)
        {
            continue;
        }
        if (rv != SCARD_S_SUCCESS)
        {
            if (rv == SCARD_E_NO_SERVICE || rv == SCARD_E_SERVICE_STOPPED)
            {
                SCardReleaseContext(s_ctx);
                s_ctx_ok = false;
            }
            break;
        }
        DWORD pnp = st[n].dwEventState & ~(DWORD)SCARD_STATE_CHANGED;
        if (pnp_known && (st[n].dwEventState & SCARD_STATE_CHANGED) && (pnp >> 16) != (st[n].dwCurrentState >> 16))
        {
            break; /* readers added or removed: list them again */
        }
        if (!pnp_known && (pnp >> 16))
        {
            st[n].dwCurrentState = pnp; /* pcscd's count, to wait for it to change */
            pnp_known = true;
        }
        bool gone = false;
        for (int i = 0; i < n; i++)
        {
            DWORD was = st[i].dwCurrentState, now = st[i].dwEventState;
            if (!(now & SCARD_STATE_CHANGED))
            {
                continue;
            }
            st[i].dwCurrentState = now & ~SCARD_STATE_CHANGED;
            if (now & (SCARD_STATE_UNKNOWN | SCARD_STATE_UNAVAILABLE | SCARD_STATE_IGNORE))
            {
                gone = true;
            }
            else if ((now & SCARD_STATE_PRESENT) && !(was & SCARD_STATE_PRESENT) && !(now & SCARD_STATE_MUTE))
            {
                pcsc_read(st[i].szReader);
            }
        }
        if (gone)
        {
            break;
        }
    }
    free(names);
    return true;
}
#endif

/* ---- libnfc --------------------------------------------------------------- */
#ifdef TT_NFC_LIBNFC

static nfc_context *s_nfc;

static bool nfc_read16(nfc_device *dev, int page, uint8_t out[16])
{
    const uint8_t cmd[2] = {0x30, (uint8_t)page};
    return nfc_initiator_transceive_bytes(dev, cmd, sizeof cmd, out, 16, -1) == 16;
}

static bool libnfc_session(void)
{
    static bool said_none;
    if (!s_nfc)
    {
        nfc_init(&s_nfc);
        if (!s_nfc)
        {
            return false;
        }
    }
    nfc_device *dev = nfc_open(s_nfc, NULL);
    if (!dev)
    {
        if (!said_none)
        {
            ESP_LOGI(TAG, "libnfc: no reader");
            said_none = true;
        }
        return false;
    }
    said_none = false;
    if (nfc_initiator_init(dev) < 0)
    {
        nfc_close(dev);
        return false;
    }
    ESP_LOGI(TAG, "libnfc reader: %s", nfc_device_get_name(dev));
    const nfc_modulation mod = {.nmt = NMT_ISO14443A, .nbr = NBR_106};
    for (;;)
    {
        nfc_target t;
        int r = nfc_initiator_poll_target(dev, &mod, 1, 2, 2, &t);
        if (r == NFC_ETIMEOUT || r == 0)
        {
            continue;
        }
        if (r < 0)
        {
            ESP_LOGW(TAG, "libnfc: %s", nfc_strerror(dev));
            break; /* unplugged, or the reader stopped answering */
        }
        uint8_t uid[10];
        int uid_len = (int)t.nti.nai.szUidLen;
        if (uid_len > 10)
        {
            uid_len = 10;
        }
        memcpy(uid, t.nti.nai.abtUid, (size_t)uid_len);
        uint8_t cc[16];
        if (nfc_read16(dev, 3, cc))
        {
            static uint8_t user[USER_MAX];
            size_t want = user_size(cc), got = 0;
            memset(user, 0, sizeof user);
            while (got < want)
            {
                uint8_t b[16];
                if (!nfc_read16(dev, PAGE_FIRST + (int)(got / 4), b))
                {
                    break;
                }
                size_t take = want - got < 16 ? want - got : 16;
                memcpy(user + got, b, take);
                got += take;
            }
            if (got)
            {
                found(uid, uid_len, user, got);
            }
        }
        /* One read per tap: wait for the chip to leave. */
        while (nfc_initiator_target_is_present(dev, NULL) == 0)
        {
            usleep(300 * 1000);
        }
    }
    nfc_close(dev);
    return true;
}
#endif

/* ---- the test chip (desktop builds only: TT_NFC_TEST_CHIP) ------------------- */
#ifdef TT_NFC_TEST_CHIP

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    c = tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Hex digits of one line into `out`; `#` starts a comment. */
static size_t hexline(const char *line, uint8_t *out, size_t max)
{
    size_t n = 0;
    int hi = -1;
    for (const char *p = line; *p && *p != '#' && n < max; p++)
    {
        int v = hexval((unsigned char)*p);
        if (v < 0)
        {
            continue;
        }
        if (hi < 0)
        {
            hi = v;
        }
        else
        {
            out[n++] = (uint8_t)(hi << 4 | v);
            hi = -1;
        }
    }
    return n;
}

static void fake_read(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
    {
        ESP_LOGW(TAG, "test chip %s: cannot open it", path);
        return;
    }
    static uint8_t user[USER_MAX];
    uint8_t uid[10];
    int uid_len = -1;
    size_t n = 0;
    char line[512];
    while (fgets(line, sizeof line, f))
    {
        uint8_t b[256];
        size_t k = hexline(line, b, sizeof b);
        if (k == 0)
        {
            continue;
        }
        if (uid_len < 0)
        {
            uid_len = k > 10 ? 10 : (int)k;
            memcpy(uid, b, (size_t)uid_len);
            continue;
        }
        if (k > USER_MAX - n)
        {
            k = USER_MAX - n;
        }
        memcpy(user + n, b, k);
        n += k;
    }
    fclose(f);
    if (uid_len < 0)
    {
        ESP_LOGW(TAG, "test chip %s: no UID line", path);
        return;
    }
    found(uid, uid_len, user, n);
}

static void fake_loop(const char *path)
{
    ESP_LOGI(TAG, "test chip: %s", path);
    struct timespec last = {0};
    for (;;)
    {
        struct stat sb;
        if (stat(path, &sb) == 0 &&
            (sb.st_mtim.tv_sec != last.tv_sec || sb.st_mtim.tv_nsec != last.tv_nsec))
        {
            last = sb.st_mtim;
            fake_read(path);
        }
        usleep(500 * 1000);
    }
}

#endif

/* ---- the thread --------------------------------------------------------------- */

static char s_mode[16];
static char s_fake[256];

static void *nfc_thread(void *arg)
{
    (void)arg;
#ifdef TT_NFC_TEST_CHIP
    if (s_fake[0])
    {
        fake_loop(s_fake);
    }
#endif
    bool want_pcsc = !strcmp(s_mode, "auto") || !strcmp(s_mode, "pcsc");
    bool want_libnfc = !strcmp(s_mode, "auto") || !strcmp(s_mode, "libnfc");
    for (;;)
    {
        bool used = false;
        int64_t began = esp_timer_get_time();
#ifdef TT_NFC_PCSC
        if (want_pcsc)
        {
            used = pcsc_session();
        }
#endif
#ifdef TT_NFC_LIBNFC
        if (!used && want_libnfc)
        {
            used = libnfc_session();
        }
#endif
        (void)want_pcsc;
        (void)want_libnfc;
        if (!used)
        {
            sleep(3);
        }
        else if (esp_timer_get_time() - began < 1000 * 1000)
        {
            usleep(500 * 1000); /* a session that ends at once must not spin */
        }
    }
    return NULL;
}

void nfc_usb_start(void)
{
    snprintf(s_mode, sizeof s_mode, "%s", tt_conf_get("nfc", "auto"));
#ifdef TT_NFC_TEST_CHIP
    snprintf(s_fake, sizeof s_fake, "%s", tt_conf_get("nfc_fake", ""));
#endif
    if (!strcmp(s_mode, "none") && !s_fake[0])
    {
        ESP_LOGI(TAG, "off (nfc = none)");
        return;
    }
    if (strcmp(s_mode, "auto") && strcmp(s_mode, "pcsc") && strcmp(s_mode, "libnfc") && strcmp(s_mode, "none"))
    {
        ESP_LOGW(TAG, "nfc = %s is not a choice (auto, pcsc, libnfc, none): using auto", s_mode);
        snprintf(s_mode, sizeof s_mode, "auto");
    }
#if !defined(TT_NFC_PCSC) && !defined(TT_NFC_LIBNFC)
    if (!s_fake[0])
    {
        ESP_LOGI(TAG, "built without PC/SC and libnfc: no reader");
        return;
    }
#endif
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, nfc_thread, NULL) != 0)
    {
        ESP_LOGE(TAG, "could not start the reader thread");
    }
    pthread_attr_destroy(&at);
}
