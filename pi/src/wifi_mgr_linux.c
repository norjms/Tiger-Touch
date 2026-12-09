/* Wi-Fi on Raspberry Pi OS: NetworkManager does the work (nmcli), and any
 * network the system is on counts as connected, Ethernet included. Without
 * NetworkManager (a desktop) there is nothing to set up: the device is
 * connected when the computer is. TT_FAKE_WIFI=1 lists made-up networks, for
 * testing the screens. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "wifi_mgr.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "run_cmd.h"

static const char *TAG = "wifi";

static volatile bool s_attempt, s_retrying, s_failed, s_tried;

static bool fake(void)
{
    const char *f = getenv("TT_FAKE_WIFI");
    return f && *f == '1';
}

static bool have_nmcli(void)
{
    static int have = -1;
    if (have < 0)
    {
        const char *argv[] = {"nmcli", "--version", NULL};
        have = tt_run(argv, NULL, 0, 3000) == 0;
        if (!have)
        {
            ESP_LOGI(TAG, "NetworkManager not found: the computer's own network is used as it is");
        }
    }
    return have;
}

/* The first interface (not loopback) that is up with an IPv4 address; Wi-Fi first. */
static bool find_link(char ifname[IF_NAMESIZE], char ip[16])
{
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) != 0)
    {
        return false;
    }
    bool found = false, wifi = false;
    for (struct ifaddrs *a = ifa; a; a = a->ifa_next)
    {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || (a->ifa_flags & IFF_LOOPBACK) ||
            !(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_RUNNING))
        {
            continue;
        }
        char path[128];
        snprintf(path, sizeof path, "/sys/class/net/%s/wireless", a->ifa_name);
        const bool is_wifi = access(path, F_OK) == 0;
        if (found && (wifi || !is_wifi))
        {
            continue;
        }
        found = true;
        wifi = is_wifi;
        snprintf(ifname, IF_NAMESIZE, "%s", a->ifa_name);
        inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr, ip, 16);
    }
    freeifaddrs(ifa);
    return found;
}

static bool is_wireless(const char *ifname)
{
    char path[128];
    snprintf(path, sizeof path, "/sys/class/net/%s/wireless", ifname);
    return access(path, F_OK) == 0;
}

void wifi_mgr_init(void)
{
    if (fake())
    {
        ESP_LOGI(TAG, "made-up networks (TT_FAKE_WIFI)");
    }
}

/* Splits one line of nmcli -t output on unescaped ':' (in place). */
static int split_terse(char *line, char **f, int max)
{
    int n = 0;
    char *w = line, *start = line;
    for (char *r = line;; r++)
    {
        if (*r == '\\' && r[1])
        {
            *w++ = *++r;
            continue;
        }
        if (*r == ':' || *r == '\0')
        {
            const bool end = *r == '\0';
            *w++ = '\0';
            if (n < max)
            {
                f[n++] = start;
            }
            start = w;
            if (end)
            {
                break;
            }
            continue;
        }
        *w++ = *r;
    }
    return n;
}

int wifi_mgr_scan(wifi_net_t *out, int max)
{
    if (fake())
    {
        static const wifi_net_t F[] = {
            {"Workshop", -48, true}, {"Home-5G", -57, true}, {"Garage", -71, true}, {"Guest", -80, false}};
        const int n = (int)(sizeof F / sizeof F[0]) < max ? (int)(sizeof F / sizeof F[0]) : max;
        memcpy(out, F, sizeof F[0] * (size_t)n);
        vTaskDelay(pdMS_TO_TICKS(800));
        return n;
    }
    if (!have_nmcli())
    {
        return -1;
    }
    static char buf[16384];
    const char *argv[] = {"nmcli", "-t", "-f", "SSID,SIGNAL,SECURITY", "device", "wifi", "list", "--rescan", "yes", NULL};
    if (tt_run(argv, buf, sizeof buf, 20000) != 0)
    {
        return -1;
    }
    int n = 0;
    for (char *save = NULL, *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
    {
        char *f[3];
        if (split_terse(line, f, 3) < 3 || !f[0][0])
        {
            continue;
        }
        const int pct = atoi(f[1]);
        const int8_t rssi = (int8_t)(pct / 2 - 100); /* NetworkManager's own conversion, inverted */
        int i = 0;
        while (i < n && strcmp(out[i].ssid, f[0]) != 0)
        {
            i++;
        }
        if (i < n)
        {
            if (rssi > out[i].rssi)
            {
                out[i].rssi = rssi;
            }
            continue;
        }
        if (n >= max)
        {
            continue;
        }
        snprintf(out[n].ssid, sizeof out[n].ssid, "%s", f[0]);
        out[n].rssi = rssi;
        out[n].secure = f[2][0] && strcmp(f[2], "--") != 0;
        n++;
    }
    /* strongest first */
    for (int i = 1; i < n; i++)
    {
        for (int j = i; j > 0 && out[j].rssi > out[j - 1].rssi; j--)
        {
            const wifi_net_t t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    }
    return n;
}

/* The SSID NetworkManager is connected to, if any. */
static bool active_ssid(char ssid[33], int *signal)
{
    if (!have_nmcli())
    {
        return false;
    }
    char buf[8192];
    const char *argv[] = {"nmcli", "-t", "-f", "ACTIVE,SSID,SIGNAL,CHAN", "device", "wifi", "list", "--rescan", "no", NULL};
    if (tt_run(argv, buf, sizeof buf, 5000) != 0)
    {
        return false;
    }
    for (char *save = NULL, *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
    {
        char *f[4];
        if (split_terse(line, f, 4) >= 3 && strcmp(f[0], "yes") == 0)
        {
            snprintf(ssid, 33, "%s", f[1]);
            if (signal)
            {
                *signal = atoi(f[2]);
            }
            return true;
        }
    }
    return false;
}

esp_err_t wifi_mgr_connect(const char *ssid, const char *pass, uint32_t timeout_ms)
{
    s_attempt = true;
    s_tried = true;
    esp_err_t r = ESP_FAIL;
    if (fake() || !have_nmcli())
    {
        vTaskDelay(pdMS_TO_TICKS(fake() ? 1500 : 0));
        r = wifi_mgr_connected() ? ESP_OK : ESP_FAIL;
    }
    else
    {
        char cur[33] = "";
        if (active_ssid(cur, NULL) && strcmp(cur, ssid) == 0 && wifi_mgr_connected())
        {
            r = ESP_OK; /* already there: nothing to disturb */
        }
        else
        {
            char wait[12];
            snprintf(wait, sizeof wait, "%u", (unsigned)((timeout_ms + 999) / 1000));
            const char *with_pass[] = {"nmcli", "--wait", wait, "device", "wifi", "connect", ssid, "password", pass, NULL};
            const char *open_net[] = {"nmcli", "--wait", wait, "device", "wifi", "connect", ssid, NULL};
            const int rc = tt_run(pass && *pass ? with_pass : open_net, NULL, 0, (int)timeout_ms + 5000);
            r = rc == 0 ? ESP_OK : ESP_FAIL;
            ESP_LOGI(TAG, "connecting to '%s': %s", ssid, r == ESP_OK ? "done" : "failed");
        }
    }
    s_failed = r != ESP_OK;
    s_attempt = false;
    return r;
}

bool wifi_mgr_connected(void)
{
    char ifn[IF_NAMESIZE], ip[16];
    return find_link(ifn, ip);
}

wifi_state_t wifi_mgr_state(void)
{
    if (s_attempt)
    {
        return WIFI_STATE_CONNECTING;
    }
    if (wifi_mgr_connected())
    {
        return WIFI_STATE_CONNECTED;
    }
    if (s_retrying)
    {
        return WIFI_STATE_CONNECTING;
    }
    if (s_failed)
    {
        return WIFI_STATE_FAILED;
    }
    return s_tried ? WIFI_STATE_FAILED : WIFI_STATE_DOWN;
}

void wifi_mgr_set_retrying(bool retrying)
{
    s_retrying = retrying;
}

/* dBm from /proc/net/wireless for the given interface; 0 when none. */
static int proc_rssi(const char *ifname)
{
    FILE *f = fopen("/proc/net/wireless", "r");
    if (!f)
    {
        return 0;
    }
    char line[256];
    int r = 0;
    while (fgets(line, sizeof line, f))
    {
        char name[IF_NAMESIZE + 2];
        float link, level;
        if (sscanf(line, " %17[^:]: %*s %f %f", name, &link, &level) == 3 && strcmp(name, ifname) == 0)
        {
            r = (int)level;
            break;
        }
    }
    fclose(f);
    return r;
}

int wifi_mgr_rssi(void)
{
    char ifn[IF_NAMESIZE], ip[16];
    if (!find_link(ifn, ip))
    {
        return 0;
    }
    if (!is_wireless(ifn))
    {
        return -40; /* wired: shown as a strong link */
    }
    const int r = proc_rssi(ifn);
    return r < 0 ? r : -60;
}

bool wifi_mgr_sync_time(uint32_t timeout_ms)
{
    /* The system keeps the clock (systemd-timesyncd). Wait for a plausible one. */
    const time_t floor_2025 = 1735689600;
    for (uint32_t waited = 0;; waited += 250)
    {
        if (time(NULL) > floor_2025)
        {
            return true;
        }
        if (waited >= timeout_ms)
        {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

bool wifi_mgr_country(char out[3])
{
    char buf[2048];
    const char *argv[] = {"iw", "reg", "get", NULL};
    if (!wifi_mgr_connected() || tt_run(argv, buf, sizeof buf, 3000) != 0)
    {
        return false;
    }
    const char *c = strstr(buf, "country ");
    if (!c || c[8] < 'A' || c[8] > 'Z' || c[9] < 'A' || c[9] > 'Z' || (c[8] == '0' && c[9] == '0'))
    {
        return false;
    }
    out[0] = c[8];
    out[1] = c[9];
    out[2] = 0;
    return true;
}

bool wifi_mgr_info(wifi_link_info_t *out)
{
    memset(out, 0, sizeof *out);
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out->mac, sizeof out->mac, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    char ifn[IF_NAMESIZE];
    if (!find_link(ifn, out->ip))
    {
        return false;
    }
    if (fake())
    {
        snprintf(out->ssid, sizeof out->ssid, "Workshop");
        out->rssi = -48;
        out->channel = 6;
        return true;
    }
    if (is_wireless(ifn))
    {
        int sig = 0;
        if (!active_ssid(out->ssid, &sig))
        {
            snprintf(out->ssid, sizeof out->ssid, "%s", ifn);
        }
        out->rssi = proc_rssi(ifn);
        if (!out->rssi && sig)
        {
            out->rssi = sig / 2 - 100;
        }
    }
    else
    {
        snprintf(out->ssid, sizeof out->ssid, "%s (wired)", ifn);
        out->rssi = -40;
    }
    return true;
}
