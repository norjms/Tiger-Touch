/* drivercheck: runs one of the HTTP printer drivers (Klipper, OctoPrint,
 * PrusaLink) without the screen, against a real printer or against
 * tests/printer_stubs.py, and prints what the dashboard would show.
 *
 *   drivercheck BRAND HOST:PORT [--key KEY] [--user USER] [--pass PASS]
 *               [--seconds N] [--controls]
 *
 * BRAND is klipper, octoprint or prusa. With --controls it then sends pause,
 * resume, light on and stop, a few seconds apart, and prints the state after
 * each. Exit status 0 when the printer answered and every command was taken. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cloud.h"
#include "printer_driver.h"

static const char *state_name(pv_state_t s)
{
    switch (s)
    {
    case PV_IDLE:
        return "idle";
    case PV_PRINTING:
        return "printing";
    case PV_PAUSED:
        return "paused";
    case PV_DONE:
        return "done";
    case PV_ERROR:
        return "error";
    }
    return "?";
}

static void show(const printer_driver_t *d, void *ctx, printer_view_t *v)
{
    memset(v, 0, sizeof *v);
    d->snapshot(ctx, v);
    printf("online=%d state=%s progress=%d%% file=\"%s\" layer=%d/%d left=%ds nozzle=%.1f/%.1f bed=%.1f/%.1f "
           "chamber=%.1f control=%d light=%d/%d notice=\"%s\"\n",
           v->online, state_name(v->state), v->progress, v->file, v->layer, v->total_layer, v->left_s, v->nozzle,
           v->nozzle_target, v->bed, v->bed_target, v->chamber, v->can_control, v->can_light, v->light_on, v->notice);
    fflush(stdout);
}

static void watch(const printer_driver_t *d, void *ctx, printer_view_t *v, int seconds)
{
    for (int i = 0; i < seconds; i++)
    {
        sleep(1);
        show(d, ctx, v);
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        fprintf(stderr, "usage: %s BRAND HOST:PORT [--key K] [--user U] [--pass P] [--seconds N] [--controls]\n",
                argv[0]);
        return 2;
    }
    account_printer_t p;
    memset(&p, 0, sizeof p);
    snprintf(p.brand, sizeof p.brand, "%s", argv[1]);
    snprintf(p.ip, sizeof p.ip, "%s", argv[2]);
    snprintf(p.name, sizeof p.name, "check %s", argv[1]);
    snprintf(p.id, sizeof p.id, "check-%s", argv[1]);
    int seconds = 6;
    bool controls = false;
    for (int i = 3; i < argc; i++)
    {
        const char *a = argv[i];
        const char *val = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--key"))
        {
            snprintf(p.key, sizeof p.key, "%s", val);
            i++;
        }
        else if (!strcmp(a, "--user"))
        {
            snprintf(p.user, sizeof p.user, "%s", val);
            i++;
        }
        else if (!strcmp(a, "--pass"))
        {
            snprintf(p.cc, sizeof p.cc, "%s", val);
            i++;
        }
        else if (!strcmp(a, "--seconds"))
        {
            seconds = atoi(val);
            i++;
        }
        else if (!strcmp(a, "--controls"))
        {
            controls = true;
        }
    }

    const printer_driver_t *d = drivers_for(&p);
    if (!d)
    {
        fprintf(stderr, "no driver for brand \"%s\"\n", p.brand);
        return 2;
    }
    printf("driver %s, support %d\n", d->brand, d->support ? (int)d->support(&p) : -1);
    void *ctx = d->start(&p);
    if (!ctx)
    {
        fprintf(stderr, "the driver did not start\n");
        return 1;
    }
    printer_view_t v;
    watch(d, ctx, &v, seconds);
    bool ok = v.online;

    if (controls)
    {
        static const struct
        {
            pv_control_t cmd;
            const char *name;
        } steps[] = {
            {PV_CTL_PAUSE, "pause"},
            {PV_CTL_RESUME, "resume"},
            {PV_CTL_LIGHT_ON, "light on"},
            {PV_CTL_STOP, "stop"},
        };
        for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++)
        {
            bool skip = steps[i].cmd >= PV_CTL_LIGHT_ON ? !v.can_light : !v.can_control;
            if (skip || !d->control)
            {
                printf("-- %s: not offered by this connection\n", steps[i].name);
                continue;
            }
            bool taken = d->control(ctx, steps[i].cmd);
            printf("-- %s: %s\n", steps[i].name, taken ? "taken" : "REFUSED");
            fflush(stdout);
            ok = ok && taken;
            watch(d, ctx, &v, 3);
        }
    }
    d->stop(ctx);
    printf("%s\n", ok ? "RESULT ok" : "RESULT failed");
    return ok ? 0 : 1;
}
