#pragma once
#include <stddef.h>
/* Runs argv[0] (looked up in PATH) without a shell, collects up to cap-1 bytes
 * of its standard output into out, and returns its exit status, or -1 when it
 * could not run or ran past timeout_ms (it is then killed). */
int tt_run(const char *const argv[], char *out, size_t cap, int timeout_ms);
