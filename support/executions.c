#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/pidfd.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PIDFD_SIGNAL_PROCESS_GROUP
#define PIDFD_SIGNAL_PROCESS_GROUP (1U << 2)
#endif

#define TOMOE_PROCESS_MAX_ARGS 128U
#define TOMOE_PROCESS_MAX_ENV 4096U
#define TOMOE_PROCESS_MAX_ARG_BYTES (1024U * 1024U)
#define TOMOE_PROCESS_MAX_ENV_BYTES (1024U * 1024U)
#define TOMOE_PROCESS_MAX_PATH_COMPONENTS 256U

extern char **environ;
struct execution { int pidfd, out, err, status, code; pid_t pid; };

int tomoe_exec_supported(void) {
    int fd = pidfd_open(getpid(), 0);
    if (fd < 0) return -errno;
    int r = pidfd_send_signal(fd, 0, NULL, PIDFD_SIGNAL_PROCESS_GROUP), err = errno;
    close(fd);
    return r == 0 || err == ESRCH ? 1 : -err;
}

static void close_fd(int *fd) { if (*fd >= 0) close(*fd); *fd = -1; }
static void record_pid(struct execution *j) { pid_t p = pidfd_getpid(j->pidfd); j->pid = p > 0 ? p : 0; }
static void kill_reap(pid_t child) { kill(child, SIGKILL); while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {} }

static void child_reset_signals(void) {
    struct sigaction act = { .sa_handler = SIG_DFL };
    sigset_t mask;
    setpgid(0, 0);
    sigemptyset(&act.sa_mask);
    for (int n = 1; n < NSIG; n++) sigaction(n, &act, NULL);
    sigemptyset(&mask);
    sigprocmask(SIG_SETMASK, &mask, NULL);
}

static int child_open_null_stdin(void) {
    int null = open("/dev/null", O_RDONLY);
    if (null >= 0 && null != STDIN_FILENO) {
        if (dup2(null, STDIN_FILENO) < 0) return -1;
        close(null);
    }
    return 0;
}

static int start_dependent(int *pidfd, char *const argv[], char *const envp[]) {
    pid_t parent = getpid(), child = fork();
    if (child < 0) return errno;
    if (child == 0) {
        child_reset_signals();
        (void)child_open_null_stdin();
        closefrom(3);
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(127);
        execvpe(argv[0], argv, envp);
        _exit(127);
    }
    setpgid(child, child);
    int fd = pidfd_open(child, 0);
    if (fd < 0) { int err = errno; kill_reap(child); return err; }
    *pidfd = fd;
    return 0;
}

struct spawn_context {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    int actions_ready, attr_ready, cwd_fd;
};

static void spawn_context_destroy(struct spawn_context *c) {
    if (c->attr_ready) { posix_spawnattr_destroy(&c->attr); c->attr_ready = 0; }
    if (c->actions_ready) { posix_spawn_file_actions_destroy(&c->actions); c->actions_ready = 0; }
    close_fd(&c->cwd_fd);
}

static int open_spawn_cwd(const char *cwd) {
    int fd = open(cwd, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -errno;
    if (fd < 3) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3), err = errno;
        close(fd);
        if (copy < 0) return -err;
        fd = copy;
    }
    return fd;
}

static int spawn_context_init(struct spawn_context *c, const char *cwd, int out_fd, int err_fd) {
    sigset_t mask, defs;
    int r;
    *c = (struct spawn_context){ .cwd_fd = -1 };
    if ((r = posix_spawn_file_actions_init(&c->actions))) goto fail;
    c->actions_ready = 1;
    if ((r = posix_spawnattr_init(&c->attr))) goto fail;
    c->attr_ready = 1;
    if (cwd) {
        if ((c->cwd_fd = open_spawn_cwd(cwd)) < 0) { r = -c->cwd_fd; goto fail; }
        if ((r = posix_spawn_file_actions_addfchdir_np(&c->actions, c->cwd_fd))) goto fail;
    }
    if ((r = posix_spawn_file_actions_addopen(&c->actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0))) goto fail;
    if (out_fd >= 0 && (r = posix_spawn_file_actions_adddup2(&c->actions, out_fd, STDOUT_FILENO))) goto fail;
    if (err_fd >= 0 && (r = posix_spawn_file_actions_adddup2(&c->actions, err_fd, STDERR_FILENO))) goto fail;
    if ((r = posix_spawn_file_actions_addclosefrom_np(&c->actions, 3))) goto fail;
    sigemptyset(&mask);
    sigfillset(&defs);
    if ((r = posix_spawnattr_setsigmask(&c->attr, &mask)) ||
        (r = posix_spawnattr_setsigdefault(&c->attr, &defs)) ||
        (r = posix_spawnattr_setpgroup(&c->attr, 0)) ||
        (r = posix_spawnattr_setflags(&c->attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF)))
        goto fail;
    return 0;
fail:
    spawn_context_destroy(c);
    return r;
}

static struct execution *alloc_job(void) {
    struct execution *j = calloc(1, sizeof(*j));
    if (j) j->pidfd = j->out = j->err = -1;
    return j;
}

struct execution *tomoe_exec_start(const char *command, int *error) {
    struct execution *job = alloc_job();
    struct spawn_context ctx = { .cwd_fd = -1 };
    int out[2] = {-1, -1}, err[2] = {-1, -1}, r = ENOMEM;
    if (!job) goto fail;
    if (pipe2(out, O_CLOEXEC) < 0 || pipe2(err, O_CLOEXEC) < 0 ||
        fcntl(out[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(err[0], F_SETFL, O_NONBLOCK) < 0) {
        r = errno; goto fail;
    }
    if ((r = spawn_context_init(&ctx, NULL, out[1], err[1]))) goto fail;
    char *argv[] = {"sh", "-c", (char *)command, NULL};
    r = pidfd_spawnp(&job->pidfd, "sh", &ctx.actions, &ctx.attr, argv, environ);
    spawn_context_destroy(&ctx);
    if (r) goto fail;
    record_pid(job);
    close(out[1]); close(err[1]);
    job->out = out[0]; job->err = err[0];
    *error = 0;
    return job;
fail:
    spawn_context_destroy(&ctx);
    for (int i = 0; i < 2; i++) { close_fd(&out[i]); close_fd(&err[i]); }
    free(job);
    *error = r;
    return NULL;
}

static int validate_vector(char *const vec[], size_t max_entries, size_t max_bytes, int env) {
    size_t total = 0;
    if (!vec) return EINVAL;
    for (size_t i = 0; i <= max_entries; i++) {
        const char *e = vec[i];
        if (!e) return (!env && i == 0) ? EINVAL : 0;
        if (i == max_entries || total >= max_bytes) return E2BIG;
        size_t room = max_bytes - total, len = strnlen(e, room + 1);
        if (len >= room) return E2BIG;
        if (env && (len == 0 || e[0] == '=' || !memchr(e, '=', len))) return EINVAL;
        total += len + 1;
    }
    return E2BIG;
}

static int validate_process_arguments(char *const argv[], char *const envp[]) {
    int r = validate_vector(argv, TOMOE_PROCESS_MAX_ARGS, TOMOE_PROCESS_MAX_ARG_BYTES, 0);
    if (r) return r;
    if (argv[0][0] == '\0') return EINVAL;
    return validate_vector(envp, TOMOE_PROCESS_MAX_ENV, TOMOE_PROCESS_MAX_ENV_BYTES, 1);
}

static int resolve_search_path(char *const envp[], const char **out_path, char **out_alloc) {
    *out_alloc = NULL;
    for (size_t i = 0; envp[i]; i++) {
        if (!strncmp(envp[i], "PATH=", 5)) { *out_path = envp[i] + 5; return 0; }
    }
    long sz = confstr(_CS_PATH, NULL, 0);
    if (sz > 0 && (unsigned long)sz <= TOMOE_PROCESS_MAX_ENV_BYTES) {
        char *buf = malloc((size_t)sz);
        if (!buf) return ENOMEM;
        if (!confstr(_CS_PATH, buf, (size_t)sz)) { free(buf); return errno ? errno : EIO; }
        *out_path = *out_alloc = buf;
    } else {
        *out_path = "/bin:/usr/bin";
    }
    return 0;
}

static char *path_candidate(const char *cwd, const char *comp, size_t len, const char *file, size_t flen) {
    size_t pfx = cwd && *cwd && comp[0] != '/' ? strlen(cwd) + 1 : 0;
    if (len > SIZE_MAX - flen - pfx - 3) return NULL;
    char *c = malloc(pfx + len + (len ? 1 : 0) + flen + 1);
    if (!c) return NULL;
    size_t at = 0;
    if (pfx) { memcpy(c, cwd, pfx - 1); at = pfx - 1; c[at++] = '/'; }
    if (len) { memcpy(c + at, comp, len); at += len; c[at++] = '/'; }
    memcpy(c + at, file, flen + 1);
    return c;
}

static int spawn_from_path(int *pidfd, const char *file, const posix_spawn_file_actions_t *actions,
                           const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    const char *path = NULL;
    char *alloc = NULL;
    int r = resolve_search_path(envp, &path, &alloc), saved = ENOENT;
    if (r) return r;
    size_t flen = strlen(file), comps = 0;
    for (const char *comp = path; ; ) {
        if (comps++ >= TOMOE_PROCESS_MAX_PATH_COMPONENTS) { free(alloc); return E2BIG; }
        const char *sep = strchr(comp, ':');
        size_t dlen = sep ? (size_t)(sep - comp) : strlen(comp);
        char *cand = dlen ? path_candidate(NULL, comp, dlen, file, flen) : (char *)file;
        if (!cand) { free(alloc); return dlen > SIZE_MAX - flen - 2 ? E2BIG : ENOMEM; }
        r = pidfd_spawn(pidfd, cand, actions, attr, argv, envp);
        if (dlen) free(cand);
        if (!r) { free(alloc); return 0; }
        if (r == EACCES) saved = EACCES;
        else if (r != ENOENT && r != ENOTDIR) { free(alloc); return r; }
        if (!sep) break;
        comp = sep + 1;
    }
    free(alloc);
    return saved;
}

struct execution *tomoe_process_start(char *const argv[], const char *cwd, char *const envp[], int *error) {
    char *const *eff = envp ? envp : environ;
    struct execution *job = NULL;
    struct spawn_context ctx = { .cwd_fd = -1 };
    int r;
    if (!error) return NULL;
    if ((r = validate_process_arguments(argv, eff))) goto fail;
    if (!(job = alloc_job())) { r = ENOMEM; goto fail; }
    if ((r = spawn_context_init(&ctx, cwd, -1, -1))) goto fail;
    r = strchr(argv[0], '/') ? pidfd_spawn(&job->pidfd, argv[0], &ctx.actions, &ctx.attr, argv, eff)
                             : spawn_from_path(&job->pidfd, argv[0], &ctx.actions, &ctx.attr, argv, eff);
    spawn_context_destroy(&ctx);
    if (r) goto fail;
    record_pid(job);
    *error = 0;
    return job;
fail:
    spawn_context_destroy(&ctx);
    free(job);
    *error = r;
    return NULL;
}

static char service_token[33], service_record_path[PATH_MAX], service_run_directory[PATH_MAX];
static unsigned long service_directory_sequence;

static void set_message(char *msg, size_t sz, const char *fmt, ...) {
    if (!msg || !sz) return;
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sz, fmt, ap); va_end(ap);
}

const char *tomoe_service_token(void) { return service_token[0] ? service_token : NULL; }
const char *tomoe_service_run_directory(void) { return service_run_directory[0] ? service_run_directory : NULL; }

static int read_start_time(pid_t pid, unsigned long long *start, char *state) {
    char path[64], text[4096];
    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0) return -1;
    text[n] = '\0';
    char *cur = strrchr(text, ')');
    if (!cur) return -1;
    for (cur++; *cur == ' '; cur++) {}
    if (state) *state = *cur;
    while (*cur && *cur != ' ') cur++;
    for (int f = 4; f <= 22; f++) {
        while (*cur == ' ') cur++;
        if (!*cur) return -1;
        char *next = NULL;
        unsigned long long v = strtoull(cur, &next, 10);
        if (next == cur) return -1;
        if (f == 22) { *start = v; return 0; }
        cur = next;
    }
    return -1;
}

static bool process_running(pid_t pid, unsigned long long start) {
    unsigned long long cur = 0;
    char st = 0;
    return !read_start_time(pid, &cur, &st) && cur == start && st != 'Z' && st != 'X';
}

static bool token_text(const char *t, size_t len) {
    if (len != sizeof(service_token) - 1) return false;
    for (size_t i = 0; i < len; i++) if (!isxdigit((unsigned char)t[i])) return false;
    return true;
}

static bool file_holds_token(const char *path, const char *needle, size_t len) {
    size_t room = 65536 + 128, keep = 0;
    char *buf = malloc(room);
    bool found = false;
    if (!buf) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        for (int round = 0; round < 64 && !found; round++) {
            ssize_t n = read(fd, buf + keep, room - keep);
            if (n <= 0) break;
            size_t tot = keep + (size_t)n;
            if (memmem(buf, tot, needle, len)) found = true;
            keep = len - 1 < tot ? len - 1 : tot;
            memmove(buf, buf + tot - keep, keep);
        }
        close(fd);
    }
    free(buf);
    return found;
}

static int kill_token_holders(const char *token) {
    char needle[64], path[64];
    int len = snprintf(needle, sizeof(needle), "TOMOE_SERVICE_TOKEN=%s", token), killed = 0;
    if (len <= 0 || (size_t)len >= sizeof(needle)) return 0;
    for (int pass = 0; pass < 50; pass++) {
        DIR *dir = opendir("/proc");
        int found = 0;
        if (!dir) break;
        for (struct dirent *e; (e = readdir(dir)); ) {
            char *end = NULL;
            long pid = strtol(e->d_name, &end, 10);
            if (!end || *end || pid <= 0 || pid == getpid()) continue;
            snprintf(path, sizeof(path), "/proc/%ld/environ", pid);
            if (!file_holds_token(path, needle, (size_t)len)) continue;
            pid_t grp = getpgid((pid_t)pid);
            if (grp > 1 && grp != getpgrp()) kill(-grp, SIGKILL);
            if (kill((pid_t)pid, SIGKILL) == 0 || errno == ESRCH) { killed++; found++; }
        }
        closedir(dir);
        if (!found) break;
        nanosleep(&(struct timespec){ .tv_nsec = 5000000 }, NULL);
    }
    return killed;
}

static int remove_tree(const char *path, int depth) {
    if (depth > 32) return -1;
    struct stat st;
    if (lstat(path, &st) < 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *dir = opendir(path);
    if (!dir) return -1;
    for (struct dirent *e; (e = readdir(dir)); ) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[PATH_MAX];
        int w = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (w >= 0 && (size_t)w < sizeof(child)) remove_tree(child, depth + 1);
    }
    closedir(dir);
    return rmdir(path);
}

static bool record_name(const char *name, pid_t *owner, unsigned long long *start) {
    size_t len = strlen(name);
    char buf[64], *end = NULL, *tail = NULL;
    if (len <= 4 || len - 4 >= sizeof(buf) || strcmp(name + len - 4, ".run")) return false;
    memcpy(buf, name, len - 4); buf[len - 4] = '\0';
    long pid = strtol(buf, &end, 10);
    if (!end || end == buf || *end != '-' || pid <= 0) return false;
    unsigned long long stamp = strtoull(end + 1, &tail, 10);
    if (!tail || *tail) return false;
    *owner = (pid_t)pid; *start = stamp;
    return true;
}

static bool join_path(char *out, size_t sz, const char *base, const char *name, size_t nlen) {
    size_t blen = strlen(base);
    if (blen + 1 + nlen + 1 > sz) return false;
    memcpy(out, base, blen); out[blen] = '/';
    memcpy(out + blen + 1, name, nlen); out[blen + 1 + nlen] = '\0';
    return true;
}

static int clear_dead_runs(const char *dir_path) {
    DIR *dir = opendir(dir_path);
    if (!dir) return -1;
    char **names = NULL;
    size_t count = 0;
    for (struct dirent *e; (e = readdir(dir)); ) {
        pid_t owner; unsigned long long start;
        if (!record_name(e->d_name, &owner, &start)) continue;
        if (count >= 1024) break;
        char **grown = realloc(names, (count + 1) * sizeof(*names));
        if (!grown) break;
        names = grown;
        if (!(names[count] = strdup(e->d_name))) break;
        count++;
    }
    closedir(dir);
    int killed = 0;
    for (size_t i = 0; i < count; i++) {
        pid_t owner; unsigned long long start;
        record_name(names[i], &owner, &start);
        if (!process_running(owner, start)) {
            char rec[PATH_MAX], run[PATH_MAX], tok[64];
            if (join_path(rec, sizeof(rec), dir_path, names[i], strlen(names[i]))) {
                ssize_t n = -1;
                int fd = open(rec, O_RDONLY | O_CLOEXEC);
                if (fd >= 0) { n = read(fd, tok, sizeof(tok) - 1); close(fd); }
                if (n > 0) {
                    tok[n] = '\0';
                    char *nl = strchr(tok, '\n');
                    if (nl) *nl = '\0';
                    if (token_text(tok, strlen(tok))) killed += kill_token_holders(tok);
                }
                if (join_path(run, sizeof(run), dir_path, names[i], strlen(names[i]) - 4))
                    remove_tree(run, 0);
                unlink(rec);
            }
        }
        free(names[i]);
    }
    free(names);
    return killed;
}

static int random_token(char *out, size_t sz) {
    unsigned char bytes[16];
    ssize_t got = -1;
    for (int i = 0; i < 8 && got != (ssize_t)sizeof(bytes); i++) {
        got = getrandom(bytes, sizeof(bytes), 0);
        if (got < 0 && errno != EINTR) break;
    }
    if (got != (ssize_t)sizeof(bytes)) {
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        for (size_t off = 0; off < sizeof(bytes); ) {
            ssize_t n = read(fd, bytes + off, sizeof(bytes) - off);
            if (n <= 0) { if (n < 0 && errno == EINTR) continue; close(fd); return -1; }
            off += (size_t)n;
        }
        close(fd);
    }
    if (sz < sizeof(bytes) * 2 + 1) return -1;
    for (size_t i = 0; i < sizeof(bytes); i++)
        snprintf(out + i * 2, sz - i * 2, "%02x", bytes[i]);
    return 0;
}

int tomoe_service_run_begin(const char *runtime, int *cleared, char *error, size_t error_size) {
    if (cleared) *cleared = 0;
    if (!runtime || runtime[0] != '/') {
        set_message(error, error_size, "The runtime directory for owned services is unavailable.");
        return -1;
    }
    char dir[PATH_MAX], rec[64], tmp[PATH_MAX + 8];
    int w = snprintf(dir, sizeof(dir), "%s/tomoe-services", runtime);
    if (w < 0 || (size_t)w >= sizeof(dir)) {
        set_message(error, error_size, "The runtime directory path is too long.");
        return -1;
    }
    if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
        set_message(error, error_size, "Cannot create %s: errno %d.", dir, errno);
        return -1;
    }
    struct stat st;
    if (lstat(dir, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) {
        set_message(error, error_size, "%s must be a directory owned by this user with mode 0700.", dir);
        return -1;
    }
    int killed = clear_dead_runs(dir);
    if (killed < 0) { set_message(error, error_size, "Cannot read %s: errno %d.", dir, errno); return -1; }
    unsigned long long start = 0;
    if (read_start_time(getpid(), &start, NULL)) {
        set_message(error, error_size, "Cannot read the compositor's start time.");
        return -1;
    }
    if (random_token(service_token, sizeof(service_token))) {
        set_message(error, error_size, "Cannot generate a session token for owned services.");
        return -1;
    }
    w = snprintf(service_run_directory, sizeof(service_run_directory), "%s/%ld-%llu", dir, (long)getpid(), start);
    if (w < 0 || (size_t)w >= sizeof(service_run_directory)) {
        set_message(error, error_size, "The service directory path is too long.");
        return -1;
    }
    w = snprintf(service_record_path, sizeof(service_record_path), "%s.run", service_run_directory);
    if (w < 0 || (size_t)w >= sizeof(service_record_path)) {
        set_message(error, error_size, "The service record path is too long.");
        return -1;
    }
    if (mkdir(service_run_directory, 0700) < 0 && errno != EEXIST) {
        set_message(error, error_size, "Cannot create %s: errno %d.", service_run_directory, errno);
        return -1;
    }
    w = snprintf(tmp, sizeof(tmp), "%s.tmp", service_record_path);
    if (w < 0 || (size_t)w >= sizeof(tmp)) {
        set_message(error, error_size, "The service record path is too long.");
        remove_tree(service_run_directory, 0);
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        set_message(error, error_size, "Cannot write %s: errno %d.", tmp, errno);
        remove_tree(service_run_directory, 0);
        return -1;
    }
    w = snprintf(rec, sizeof(rec), "%s\n", service_token);
    bool saved = write(fd, rec, (size_t)w) == w;
    close(fd);
    if (!saved || rename(tmp, service_record_path) < 0) {
        unlink(tmp);
        remove_tree(service_run_directory, 0);
        set_message(error, error_size, "Cannot write %s.", service_record_path);
        return -1;
    }
    if (cleared) *cleared = killed;
    return 0;
}

void tomoe_service_run_end(void) {
    if (service_record_path[0]) unlink(service_record_path);
    if (service_run_directory[0]) remove_tree(service_run_directory, 0);
    service_record_path[0] = service_run_directory[0] = service_token[0] = '\0';
}

static void sanitize_component(const char *t, char *out, size_t sz) {
    size_t w = 0;
    if (!sz) return;
    out[0] = '\0';
    for (const unsigned char *p = (const unsigned char *)(t ? t : ""); *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.') {
            if (w + 1 >= sz) break;
            out[w++] = (char)*p;
        } else {
            if (w + 4 >= sz) break;
            w += (size_t)snprintf(out + w, sz - w, "%%%02X", *p);
        }
    }
    out[w] = '\0';
}

char *tomoe_service_directory_create(const char *owner, const char *name, char *error, size_t error_size) {
    const char *root = tomoe_service_run_directory();
    if (!root) { set_message(error, error_size, "No session directory exists for owned services."); return NULL; }
    char oname[160], sname[160], path[PATH_MAX];
    sanitize_component(owner, oname, sizeof(oname));
    sanitize_component(name, sname, sizeof(sname));
    int w = snprintf(path, sizeof(path), "%s/%s--%s--%lu", root, oname, sname, ++service_directory_sequence);
    if (w < 0 || (size_t)w >= sizeof(path)) {
        set_message(error, error_size, "The service directory path is too long.");
        return NULL;
    }
    if (mkdir(path, 0700) < 0 && errno != EEXIST) {
        set_message(error, error_size, "Cannot create %s: errno %d.", path, errno);
        return NULL;
    }
    char *r = strdup(path);
    if (!r) set_message(error, error_size, "Cannot allocate the service directory path.");
    return r;
}

void tomoe_service_directory_remove(char *path) { if (path) { remove_tree(path, 0); free(path); } }

struct execution *tomoe_process_start_dependent(char *const argv[], char *const envp[], int *error) {
    char *const *eff = envp ? envp : environ;
    struct execution *job = NULL;
    int r;
    if (!error) return NULL;
    if ((r = validate_process_arguments(argv, eff))) goto fail;
    if (!(job = alloc_job())) { r = ENOMEM; goto fail; }
    if ((r = start_dependent(&job->pidfd, argv, eff))) goto fail;
    record_pid(job);
    *error = 0;
    return job;
fail:
    free(job);
    *error = r;
    return NULL;
}

static char *executable_path(const char *file, char *const envp[], const char *cwd) {
    if (strchr(file, '/')) return strdup(file);
    const char *path = NULL;
    char *alloc = NULL, *found = NULL;
    if (resolve_search_path(envp, &path, &alloc)) return NULL;
    size_t flen = strlen(file);
    const char *comp = path;
    for (size_t n = 0; !found && n < TOMOE_PROCESS_MAX_PATH_COMPONENTS; n++) {
        const char *sep = strchr(comp, ':');
        size_t len = sep ? (size_t)(sep - comp) : strlen(comp);
        char *cand = path_candidate(cwd, comp, len, file, flen);
        if (cand && !access(cand, X_OK)) found = realpath(cand, NULL);
        free(cand);
        if (!sep) break;
        comp = sep + 1;
    }
    free(alloc);
    return found;
}

struct execution *tomoe_process_start_service(char *const argv[], const char *cwd, char *const envp[], int *error) {
    char *const *eff = envp ? envp : environ;
    struct execution *job = NULL;
    int failure[2] = { -1, -1 }, dir = -1, r;
    if (!error) return NULL;
    if ((r = validate_process_arguments(argv, eff))) goto fail;
    char *path = executable_path(argv[0], eff, cwd);
    if (!path) { r = ENOENT; goto fail; }
    if (cwd && (dir = open_spawn_cwd(cwd)) < 0) { r = -dir; goto fail_path; }
    if (pipe2(failure, O_CLOEXEC) < 0) { r = errno; goto fail_dir; }
    pid_t parent = getpid(), child = fork();
    if (child < 0) { r = errno; goto fail_pipe; }
    if (child == 0) {
        int report = failure[1];
        child_reset_signals();
        if (dir >= 0 && fchdir(dir) < 0) goto child_fail;
        if (child_open_null_stdin() < 0) goto child_fail;
        if (report != 3) { if (dup2(report, 3) < 0) _exit(127); report = 3; }
        fcntl(report, F_SETFD, FD_CLOEXEC);
        closefrom(4);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) goto child_fail;
        execve(path, argv, eff);
    child_fail:
        { int saved = errno; ssize_t ign = write(report, &saved, sizeof(saved)); (void)ign; }
        _exit(127);
    }
    close(failure[1]); free(path); close_fd(&dir);
    int child_err = 0;
    ssize_t cnt;
    do { cnt = read(failure[0], &child_err, sizeof(child_err)); } while (cnt < 0 && errno == EINTR);
    close(failure[0]);
    if (cnt == (ssize_t)sizeof(child_err)) {
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        r = child_err ? child_err : ENOEXEC;
        goto fail;
    }
    if (!(job = alloc_job())) { kill_reap(child); r = ENOMEM; goto fail; }
    if ((job->pidfd = pidfd_open(child, 0)) < 0) { r = errno; kill_reap(child); free(job); goto fail; }
    record_pid(job);
    *error = 0;
    return job;
fail_pipe: close_fd(&failure[0]); close_fd(&failure[1]);
fail_dir:  close_fd(&dir);
fail_path: free(path);
fail:      *error = r; return NULL;
}

long tomoe_exec_read(struct execution *j, int which, void *buf, size_t sz) {
    int *fd = which ? &j->err : &j->out;
    if (*fd < 0) return 0;
    ssize_t n = read(*fd, buf, sz);
    if (n < 0) return -errno;
    if (!n) close_fd(fd);
    return n;
}

int tomoe_exec_poll(struct execution *j) {
    if (j->status) return j->status;
    siginfo_t info = {0};
    if (waitid(P_PIDFD, j->pidfd, &info, WEXITED | WNOHANG) < 0) return errno == EINTR ? 0 : -errno;
    if (info.si_pid) { j->status = info.si_code == CLD_EXITED ? 1 : 2; j->code = info.si_status; }
    return j->status;
}

int tomoe_exec_code(struct execution *j) { return j ? j->code : 0; }
int tomoe_exec_fd(struct execution *j, int w) { return !j ? -1 : (w == 0 ? j->pidfd : w == 1 ? j->out : j->err); }
int tomoe_process_pid(struct execution *j) { return j ? j->pid : 0; }

int tomoe_process_group_alive(struct execution *j) {
    if (!j || j->pidfd < 0) return -EINVAL;
    return !pidfd_send_signal(j->pidfd, 0, NULL, PIDFD_SIGNAL_PROCESS_GROUP) ? 1 : (errno == ESRCH ? 0 : -errno);
}

int tomoe_exec_stop(struct execution *j, int sig) {
    int r = pidfd_send_signal(j->pidfd, sig, NULL, PIDFD_SIGNAL_PROCESS_GROUP), err = errno;
    close_fd(&j->out); close_fd(&j->err);
    return r == 0 || err == ESRCH ? 1 : -err;
}

int tomoe_exec_release(struct execution *j) {
    if (!j->status) return -EBUSY;
    close_fd(&j->out); close_fd(&j->err); close_fd(&j->pidfd);
    free(j);
    return 1;
}
