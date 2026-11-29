#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    NVML_MAX_DEVICES = 16,
    NVML_PRIME_MS = 250,
    NVML_TIMEOUT_MS = 5000,
};

struct nvml_sample {
    unsigned index, busy, used, total, celsius;
};

static struct nvml_sample samples[NVML_MAX_DEVICES];
static unsigned sample_count;
static bool primed;
static bool unavailable;
static pid_t child = -1;
static int pipe_fd = -1;
static uint64_t spawn_ms;
static char buf[2048];
static size_t buf_len;

static uint64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)(now.tv_nsec / 1000000);
}

static bool helper_path(char *out, size_t size) {
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            int len = snprintf(out, size, "%s/../libexec/tomoe-nvml", exe);
            if (len > 0 && (size_t)len < size && access(out, X_OK) == 0) return true;
            len = snprintf(out, size, "%s/tomoe-nvml", exe);
            if (len > 0 && (size_t)len < size && access(out, X_OK) == 0) return true;
        }
    }
    const char *path = getenv("PATH");
    if (path && *path) {
        char *copy = strdup(path);
        if (copy) {
            for (char *tok = copy, *sep; tok; tok = sep) {
                sep = strchr(tok, ':');
                if (sep) *sep++ = '\0';
                if (!*tok) continue;
                int len = snprintf(out, size, "%s/tomoe-nvml", tok);
                if (len > 0 && (size_t)len < size && access(out, X_OK) == 0) {
                    free(copy);
                    return true;
                }
            }
            free(copy);
        }
    }
    return false;
}

static void nvml_parse(void) {
    unsigned count = 0;
    buf[buf_len < sizeof(buf) ? buf_len : sizeof(buf) - 1] = '\0';
    char *cursor = buf;
    while (*cursor && count < NVML_MAX_DEVICES) {
        char *eol = strchr(cursor, '\n');
        if (eol) *eol = '\0';
        struct nvml_sample s;
        if (sscanf(cursor, "%u %u %u %u %u", &s.index, &s.busy, &s.used, &s.total, &s.celsius) == 5)
            samples[count++] = s;
        if (!eol) break;
        cursor = eol + 1;
    }
    sample_count = count;
    primed = true;
}

static void nvml_reap(bool block) {
    if (child <= 0) return;
    int status = 0;
    pid_t got;
    do {
        got = waitpid(child, &status, block ? 0 : WNOHANG);
    } while (block && got < 0 && errno == EINTR);
    if (got == child) {
        if (WIFEXITED(status) && WEXITSTATUS(status) == 2) {
            unavailable = true;
            sample_count = 0;
            primed = true;
        }
        child = -1;
    } else if (got < 0 && errno == ECHILD) {
        child = -1;
    }
}

static void nvml_drain(void) {
    if (pipe_fd < 0) return;
    for (;;) {
        size_t space = sizeof(buf) - 1 - buf_len;
        char sink[256];
        ssize_t n = space ? read(pipe_fd, buf + buf_len, space) : read(pipe_fd, sink, sizeof(sink));
        if (n > 0) {
            if (space) buf_len += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        close(pipe_fd);
        pipe_fd = -1;
        nvml_parse();
        nvml_reap(true);
        return;
    }
}

static void nvml_spawn(void) {
    if (unavailable || child > 0 || pipe_fd >= 0) return;
    char path[PATH_MAX];
    if (!helper_path(path, sizeof(path))) {
        unavailable = true;
        primed = true;
        return;
    }
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return;
    int flags = fcntl(fds[0], F_GETFL, 0);
    if (flags >= 0) fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(fds[0]);
        close(fds[1]);
        return;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        close(fds[0]);
        close(fds[1]);
        return;
    }
    sigset_t empty, all;
    sigemptyset(&empty);
    sigfillset(&all);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    posix_spawnattr_setsigmask(&attr, &empty);
    posix_spawnattr_setsigdefault(&attr, &all);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclosefrom_np(&actions, 3);
    char *argv[] = { path, NULL };
    pid_t pid = -1;
    int err = posix_spawn(&pid, path, &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    if (err != 0) {
        close(fds[0]);
        unavailable = true;
        primed = true;
        return;
    }
    child = pid;
    pipe_fd = fds[0];
    buf_len = 0;
    spawn_ms = monotonic_ms();
}

unsigned tomoe_nvml_count(void) {
    nvml_drain();
    nvml_reap(false);
    if (pipe_fd >= 0 && monotonic_ms() - spawn_ms > NVML_TIMEOUT_MS) {
        close(pipe_fd);
        pipe_fd = -1;
        if (child > 0) {
            kill(child, SIGKILL);
            nvml_reap(true);
        }
    }
    if (!primed && !unavailable) {
        nvml_spawn();
        uint64_t deadline = monotonic_ms() + NVML_PRIME_MS;
        while (pipe_fd >= 0) {
            uint64_t now = monotonic_ms();
            if (now >= deadline) break;
            struct pollfd pfd = { .fd = pipe_fd, .events = POLLIN };
            int ready = poll(&pfd, 1, (int)(deadline - now));
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) break;
            nvml_drain();
        }
        nvml_reap(false);
    } else if (!unavailable && pipe_fd < 0 && child <= 0) {
        nvml_spawn();
    }
    return sample_count;
}

int tomoe_nvml_sample(unsigned index, unsigned *busy, unsigned *used, unsigned *total,
        unsigned *celsius) {
    for (unsigned i = 0; i < sample_count; i++) {
        if (samples[i].index != index) continue;
        *busy = samples[i].busy;
        *used = samples[i].used;
        *total = samples[i].total;
        *celsius = samples[i].celsius;
        return 1;
    }
    return 0;
}

int tomoe_nvml_fd(void) {
    return pipe_fd;
}

void tomoe_nvml_ready(void) {
    nvml_drain();
    nvml_reap(false);
}

void tomoe_nvml_finish(void) {
    if (pipe_fd >= 0) {
        close(pipe_fd);
        pipe_fd = -1;
    }
    if (child > 0) {
        kill(child, SIGTERM);
        nvml_reap(true);
    }
    sample_count = 0;
    buf_len = 0;
    primed = false;
    unavailable = false;
}
