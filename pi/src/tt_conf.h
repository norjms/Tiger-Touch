#pragma once
#include <stdbool.h>
/* Settings of the Linux build that the firmware keeps in its menus are not
 * here: this is the machine's own setup, read from /etc/tiger-touch/tiger-touch.conf
 * (TT_CONFIG names another file), one "key = value" per line, # for comments.
 * An environment variable TT_<KEY in capitals> wins over the file. */
const char *tt_conf_get(const char *key, const char *dflt);
int tt_conf_int(const char *key, int dflt);
bool tt_conf_bool(const char *key, bool dflt);
