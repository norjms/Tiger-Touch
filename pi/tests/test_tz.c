/* The time zone on Linux (src/tz_linux.c): the machine's own zone first, the
 * firmware's country rule when the machine has none. Each case runs in a child
 * process, since the choice is made once per process. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "esp_log.h"
#include "settings.h"
#include "tz.h"

/* Stand-ins for what tz.c and tz_linux.c call. */
static const char *s_conf_tz = "auto";

const char *tt_conf_get(const char *key, const char *dflt)
{
    return strcmp(key, "time_zone") == 0 ? s_conf_tz : dflt;
}

bool settings_get(const char *key, char *out, size_t out_size)
{
    return false;
}

bool settings_set(const char *key, const char *value)
{
    return true;
}

void settings_erase(const char *key)
{
}

static char s_last_log[128];

void tt_log(esp_log_level_t level, const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_last_log, sizeof s_last_log, fmt, ap);
    va_end(ap);
}

/* `link` is where the stand-in /etc/localtime points; NULL for no such file. */
static int run(const char *name, const char *link, const char *conf, const char *country, bool want_machine)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0)
    {
        char path[] = "/tmp/tt-test-tz-XXXXXX";
        int fd = mkstemp(path);
        close(fd);
        unlink(path);
        if (link && symlink(link, path) != 0)
        {
            _exit(3);
        }
        setenv("TT_LOCALTIME", path, 1);
        unsetenv("TZ");
        s_conf_tz = conf;
        tz_init();
        tz_from_router(country);
        const char *tz = getenv("TZ");
        unlink(path);
        const bool machine = (tz == NULL) && strcmp(s_last_log, "time zone from this machine") == 0;
        const bool country_rule = tz && strcmp(tz, "UTC0") != 0;
        _exit(want_machine ? !machine : !country_rule);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    const bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    return ok ? 0 : 1;
}

int main(void)
{
    int bad = 0;
    bad += run("machine in Chicago keeps its own zone", "/usr/share/zoneinfo/America/Chicago", "auto", "US", true);
    bad += run("relative link keeps its own zone", "../usr/share/zoneinfo/Europe/Paris", "auto", "FR", true);
    bad += run("machine on UTC takes the country's rule", "/usr/share/zoneinfo/Etc/UTC", "auto", "US", false);
    bad += run("no /etc/localtime takes the country's rule", NULL, "auto", "US", false);
    bad += run("time_zone = country takes the country's rule", "/usr/share/zoneinfo/America/Chicago", "country",
               "US", false);
    return bad ? 1 : 0;
}
