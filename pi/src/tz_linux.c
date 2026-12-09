/* The time zone on Linux: the firmware's own net/tz.c, with this machine's zone
 * put first when it has one.
 *
 * The PandaTouch can only take its zone from a country (the account's, else the
 * access point's), and the table keeps one rule per country: every screen in the
 * United States shows Eastern time. A Linux machine knows its own zone (Raspberry
 * Pi Imager sets it, and so does timedatectl), so when /etc/localtime names a
 * zone other than UTC the screen keeps it and the country's rule is set aside.
 * With none, or with UTC, the firmware's choice stands as on the PandaTouch.
 * "time_zone = country" in tiger-touch.conf always takes the firmware's choice.
 *
 * tz.c is built unchanged: its setenv("TZ", ...) and its one log line are
 * routed through the two functions below. */
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "esp_log.h"
#include "tt_conf.h"

static int tz_setenv(const char *name, const char *value, int overwrite);
static bool tz_machine(void);

#define setenv tz_setenv
#undef ESP_LOGI
#define ESP_LOGI(tag, fmt, ...)                                                                                         \
    (tz_machine() ? tt_log(ESP_LOG_INFO, tag, "time zone from this machine")                                            \
                  : tt_log(ESP_LOG_INFO, tag, fmt, __VA_ARGS__))
#include "tz.c"
#undef setenv

/* Names that all mean UTC: a machine set to one of them has told us nothing. */
static bool is_utc(const char *zone)
{
    static const char *const UTC_NAMES[] = {"UTC",       "UCT",       "GMT",       "GMT0",      "Zulu",
                                            "Universal", "Greenwich", "Etc/UTC",   "Etc/UCT",   "Etc/GMT",
                                            "Etc/GMT0",  "Etc/Zulu",  "Etc/Universal", "Etc/Greenwich"};
    if (*zone == ':')
    {
        zone++;
    }
    for (size_t i = 0; i < sizeof UTC_NAMES / sizeof UTC_NAMES[0]; i++)
    {
        if (strcmp(zone, UTC_NAMES[i]) == 0)
        {
            return true;
        }
    }
    return false;
}

/* Worked out once, at the first call, before the firmware sets TZ itself. */
static bool tz_machine(void)
{
    static int s_machine = -1;
    if (s_machine >= 0)
    {
        return s_machine == 1;
    }
    s_machine = 0;
    if (strcmp(tt_conf_get("time_zone", "auto"), "country") == 0)
    {
        return false;
    }
    const char *env = getenv("TZ");
    if (env && *env)
    {
        s_machine = !is_utc(env); /* set by whoever started the program */
        return s_machine == 1;
    }
    const char *path = getenv("TT_LOCALTIME"); /* the tests' stand-in */
    if (!path || !*path)
    {
        path = "/etc/localtime";
    }
    char link[PATH_MAX];
    const ssize_t n = readlink(path, link, sizeof link - 1);
    if (n > 0)
    {
        link[n] = '\0';
        const char *zone = strstr(link, "zoneinfo/");
        zone = zone ? zone + strlen("zoneinfo/") : link;
        s_machine = *zone && !is_utc(zone);
    }
    return s_machine == 1;
}

static int tz_setenv(const char *name, const char *value, int overwrite)
{
    if (strcmp(name, "TZ") == 0 && tz_machine())
    {
        tzset(); /* the machine's own, from /etc/localtime or the TZ it was given */
        return 0;
    }
    return setenv(name, value, overwrite);
}
