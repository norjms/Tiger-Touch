/* Tiger Touch on Linux: start the firmware's app_main() and keep the process
 * alive while its threads (LVGL, the app task, the printer links) do the work. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_app_desc.h"
#include "nfc_usb.h"
#include "settings.h"

void app_main(void);
extern char *const *tt_self_argv;

static void on_signal(int sig)
{
    (void)sig;
    /* Settings are written as they change (atomic renames), so nothing is
     * lost by leaving at once. */
    _exit(0);
}

int main(int argc, char **argv)
{
    if (argc > 1 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0))
    {
        printf("tiger-touch %s\n", esp_app_get_description()->version);
        return 0;
    }
    tt_self_argv = argv;
    signal(SIGPIPE, SIG_IGN); /* a peer that hangs up must not end the program */
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* The firmware assumes the battery the Panda Touch ships with. A Pi has none,
     * so a store without the choice (first start, factory reset) says so; the
     * owner can still switch it on in Settings, for a UPS hat. */
    settings_init();
    char b[4];
    if (!settings_get("battery", b, sizeof b))
    {
        settings_set("battery", "0");
    }
    app_main();
    nfc_usb_start(); /* after app_main: the spool card needs the screen up */
    for (;;)
    {
        pause();
    }
}
