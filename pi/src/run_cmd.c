#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "run_cmd.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static long long ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int tt_run(const char *const argv[], char *out, size_t cap, int timeout_ms)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0)
    {
        return -1;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    pid_t pid;
    const int rc = posix_spawnp(&pid, argv[0], &fa, NULL, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    if (rc != 0)
    {
        close(p[0]);
        return -1;
    }
    size_t got = 0;
    const long long deadline = ms_now() + timeout_ms;
    bool timed_out = false;
    for (;;)
    {
        const long long left = deadline - ms_now();
        if (left <= 0)
        {
            timed_out = true;
            break;
        }
        struct pollfd pf = {.fd = p[0], .events = POLLIN};
        const int pr = poll(&pf, 1, (int)left);
        if (pr < 0 && errno == EINTR)
        {
            continue;
        }
        if (pr <= 0)
        {
            timed_out = pr == 0;
            break;
        }
        char tmp[1024];
        const ssize_t n = read(p[0], tmp, sizeof tmp);
        if (n <= 0)
        {
            break;
        }
        if (out && cap > 1)
        {
            const size_t room = cap - 1 - got;
            const size_t k = (size_t)n < room ? (size_t)n : room;
            memcpy(out + got, tmp, k);
            got += k;
        }
    }
    close(p[0]);
    if (out && cap)
    {
        out[got] = 0;
    }
    if (timed_out)
    {
        kill(pid, SIGKILL);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
    {
    }
    if (timed_out || !WIFEXITED(st))
    {
        return -1;
    }
    return WEXITSTATUS(st);
}
