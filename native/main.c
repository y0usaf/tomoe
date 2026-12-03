#include "internal.h"

#include "backend.h"
#include "budget.h"
#include "desktop-session.h"
#include "policy.h"
#include "supervise.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { JSON_WIRE_VERSION = 3, CONTROL_WIRE_VERSION = 2 };

struct loop_runtime {
    bool quit;
    bool failed;
    char xwayland_display[8];
    char quit_reason[96];
};

struct loop_source {
    struct wl_event_source *source;
    loop_fd_fn fd_fn;
    loop_timer_fn timer_fn;
    void *data;
};

static struct loop_runtime loop_state;

static int loop_fd_dispatch(int fd, uint32_t mask, void *data) {
    struct loop_source *source = data;
    source->fd_fn(source->data, fd, mask);
    return 0;
}

static int loop_timer_dispatch(void *data) {
    struct loop_source *source = data;
    source->timer_fn(source->data);
    return 0;
}

struct loop_source *loop_watch_fd(struct tomoe *server, int fd, uint32_t mask, loop_fd_fn fn,
        void *data) {
    if (!server || !server->display || fd < 0) return NULL;
    struct loop_source *source = calloc(1, sizeof(*source));
    if (!source) return NULL;
    source->fd_fn = fn;
    source->data = data;
    source->source = wl_event_loop_add_fd(wl_display_get_event_loop(server->display), fd,
        mask ? mask : WL_EVENT_READABLE, loop_fd_dispatch, source);
    if (!source->source) {
        free(source);
        return NULL;
    }
    return source;
}

void loop_update_fd(struct loop_source *source, uint32_t mask) {
    if (!source || !source->source) return;
    wl_event_source_fd_update(source->source, mask ? mask : WL_EVENT_READABLE);
}

void loop_set_data(struct loop_source *source, void *data) {
    if (source) source->data = data;
}

void loop_remove(struct loop_source *source) {
    if (!source) return;
    if (source->source) wl_event_source_remove(source->source);
    free(source);
}

struct loop_source *loop_timer(struct tomoe *server, loop_timer_fn fn, void *data) {
    if (!server || !server->display) return NULL;
    struct loop_source *source = calloc(1, sizeof(*source));
    if (!source) return NULL;
    source->timer_fn = fn;
    source->data = data;
    source->source = wl_event_loop_add_timer(wl_display_get_event_loop(server->display),
        loop_timer_dispatch, source);
    if (!source->source) {
        free(source);
        return NULL;
    }
    return source;
}

void loop_timer_arm(struct loop_source *source, uint64_t delay_ms) {
    if (!source || !source->source) return;
    int delay = delay_ms > (uint64_t)INT_MAX ? INT_MAX : (int)delay_ms;
    wl_event_source_timer_update(source->source, delay);
}

uint64_t loop_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

double loop_refresh_ms(struct tomoe *server) {
    int refresh = 0;
    if (server) {
        struct output *output;
        wl_list_for_each(output, &server->outputs, link) {
            if (output->screen && output->screen->refresh > refresh)
                refresh = output->screen->refresh;
        }
    }
    if (refresh <= 0) refresh = 60000;
    return 1000.0 / refresh;
}

void loop_request_quit(struct tomoe *server) {
    (void)server;
    loop_state.quit = true;
}

void loop_request_fail(const char *reason) {
    if (loop_state.quit && loop_state.failed) return;
    loop_state.quit = true;
    loop_state.failed = true;
    snprintf(loop_state.quit_reason, sizeof(loop_state.quit_reason), "%s", reason);
}

static pv primitive_quit(int count, pv *arguments) {
    (void)count;
    (void)arguments;
    loop_state.quit = true;
    return pv_nil();
}

void loop_register_primitives(struct tomoe *server) {
    (void)server;
    prim_define("%QUIT", primitive_quit, 0, 0);
}

#ifndef TOMOE_PATH_PREFIX
#define TOMOE_PATH_PREFIX ""
#endif
#ifndef TOMOE_VERSION
#define TOMOE_VERSION "dev"
#endif

static const char *version_string(void) {
    return TOMOE_VERSION;
}

static void usage(void) {
    fputs(
        "Usage: tomoe [--socket NAME] [--backend auto|nested|headless|drm] [--bare]\n"
        "       [--config FILE] [--watch|--no-watch] [--drm_device PATH]\n"
        "       tomoe [--socket NAME] commands\n"
        "       tomoe [--socket NAME] command NAME [ARGUMENT=VALUE ...]\n"
        "       tomoe [--socket NAME] inspect|reload|mount FILE|unmount NAME|event PLIST|hit-test X Y|frames|animation|memory|timings|quit\n"
        "       tomoe [--socket NAME] msg METHOD [JSON]\n"
        "\n"
        "Default socket: tomoe-0. Default backend: auto. winit and tty mean nested and drm.\n"
        "Auto nests in an existing Wayland display, or uses DRM when none is found.\n"
        "Nested mode discovers live wayland-N sockets when WAYLAND_DISPLAY is unset.\n"
        "Extensions are trusted Common Lisp programs. --bare omits all shipped policy.\n"
        "Loads $XDG_CONFIG_HOME/tomoe/init.lisp or ~/.config/tomoe/init.lisp when present.\n"
        "--config overrides that file; --bare skips it.\n"
        "Extension sources are watched and reloaded when edited; --no-watch disables that.\n"
        "commands lists every registered command with its arguments as JSON.\n"
        "command runs one by name, aiming it with ARGUMENT=VALUE pairs, and prints the\n"
        "values it ran with; every key binding runs the same command.\n"
        "patch applies a patch source file or forms to the running session, and\n"
        "undo-patch withdraws it, restoring the definitions it replaced and removing the\n"
        "timers, processes, surfaces and bindings it owned:\n"
        "  tomoe command patch file=/path/patch.lisp\n"
        "  tomoe command patch forms='(in-package #:tomoe-user) ...'\n"
        "  tomoe command undo-patch [name=patch-1|id=1]\n"
        "event sends one data plist to a live instance as an injected input event.\n"
        "hit-test reads one screen-space point from a live instance without changing it.\n"
        "frames reads each output's frame counter, last drawn frame, buffer age, drawn pixels and frame times.\n"
        "timings reads the latency samples each path keeps when --test-timings is set; timings reset clears them.\n"
        "animation reads the configured settle times and how animation frames were paced:\n"
        "moving frames, refreshes skipped between them, samples with no elapsed time, how\n"
        "long the first frame advanced the animation, how far ahead of the frame it\n"
        "sampled, and how the cursor trail's drawn steps were spaced.\n"
        "memory reads the Lisp heap and collector, the native heap, textures and output buffers.\n"
        "X11 clients connect through DISPLAY; Xwayland starts on the first connection and runs with Tomoe's own window manager.\n"
        "Control replies are versioned Lisp data. Mutating control commands are silent on success.\n",
        stdout);
}

static int cli_error(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "tomoe: ");
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    return 1;
}

struct cli_options {
    const char *name;
    bool explicit_name;
    const char *backend;
    bool bare;
    bool config_missing;
    const char *config;
    bool watch;
    const char *drm_device;
    const char *render_node;
};

static char *absolute_source(const char *path, char *error, size_t error_size) {
    char resolved[PATH_MAX];
    if (path[0] == '/') {
        snprintf(resolved, sizeof(resolved), "%s", path);
    } else {
        char directory[PATH_MAX];
        if (!getcwd(directory, sizeof(directory))) {
            snprintf(error, error_size, "Cannot resolve %s.", path);
            return NULL;
        }
        size_t directory_length = strlen(directory), path_length = strlen(path);
        if (directory_length + path_length + 2 > sizeof(resolved)) {
            snprintf(error, error_size, "Source path is too long.");
            return NULL;
        }
        memcpy(resolved, directory, directory_length);
        resolved[directory_length] = '/';
        memcpy(resolved + directory_length + 1, path, path_length + 1);
    }
    if (access(resolved, F_OK)) {
        snprintf(error, error_size, "No extension source at %s.", path);
        return NULL;
    }
    return strdup(resolved);
}

static bool client_verb(const char *name) {
    static const char *const verbs[] = { "msg", "windows", "bindings", "commands", "command",
        "capture", "lease", "unlease", "act", "inspect", "reload",
        "mount", "unmount", "event", "hit-test", "frames", "animation", "memory", "timings",
        "quit" };
    for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++)
        if (!strcmp(name, verbs[i])) return true;
    return false;
}

static int exec_client(int argc, char **argv) {
    char binary[PATH_MAX];
    policy_binary_path(binary, sizeof(binary));
    char **args = calloc((size_t)argc + 3, sizeof(*args));
    if (!args) return cli_error("Cannot allocate the client arguments.");
    args[0] = binary;
    args[1] = "--client";
    for (int i = 0; i < argc; i++) args[i + 2] = argv[i];
    execv(binary, args);
    execvp("tomoe-policy", args);
    free(args);
    return cli_error("Cannot run %s: %s", binary, strerror(errno));
}

static int run_compositor(const struct cli_options *options);

static int run_cli(int argc, char **argv) {
    struct cli_options options = { .name = "tomoe-0", .backend = "auto", .watch = true };
    int index = 0;
    while (index < argc) {
        const char *option = argv[index++];
        if (!strcmp(option, "-h") || !strcmp(option, "--help")) {
            usage();
            return 0;
        }
        if (!strcmp(option, "-V") || !strcmp(option, "--version")) {
            printf("tomoe %s, JSON wire %d, control wire %d, native ABI %d\n", version_string(),
                JSON_WIRE_VERSION, CONTROL_WIRE_VERSION, tomoe_abi_version());
            return 0;
        }
        if (!strcmp(option, "--socket")) {
            if (index >= argc) return cli_error("--socket requires a value.");
            options.name = argv[index++];
            options.explicit_name = true;
        } else if (!strcmp(option, "--backend")) {
            if (index >= argc) return cli_error("--backend requires a value.");
            const char *value = argv[index++];
            if (!strcmp(value, "winit")) options.backend = "nested";
            else if (!strcmp(value, "tty")) options.backend = "drm";
            else options.backend = value;
        } else if (!strcmp(option, "--config")) {
            if (index >= argc) return cli_error("--config requires a value.");
            char error[512];
            char *path = absolute_source(argv[index++], error, sizeof(error));
            if (!path) {
                fprintf(stderr, "tomoe: %s\n", error);
                options.config_missing = true;
            } else {
                options.config = path;
            }
        } else if (!strcmp(option, "--drm_device")) {
            if (index >= argc) return cli_error("--drm_device requires a value.");
            options.drm_device = argv[index++];
        } else if (!strcmp(option, "--render_node")) {
            if (index >= argc) return cli_error("--render_node requires a value.");
            options.render_node = argv[index++];
        } else if (!strncmp(option, "--test-", 7)) {
            const char *spec = option + 7;
            size_t length = strcspn(spec, "=");
            char name[128];
            if (length >= sizeof(name)) return cli_error("Unknown test flag: %s", option);
            memcpy(name, spec, length);
            name[length] = '\0';
            const char *value = spec[length] == '=' ? spec + length + 1 : NULL;
            if (!tomoe_set_test_flag(name, value))
                return cli_error("Unknown test flag: %s", option);
        } else if (!strcmp(option, "--bare")) {
            options.bare = true;
        } else if (!strcmp(option, "--watch")) {
            options.watch = true;
        } else if (!strcmp(option, "--no-watch")) {
            options.watch = false;
        } else if (client_verb(option)) {
            return exec_client(argc, argv);
        } else {
            return cli_error("Unknown option or command: %s", option);
        }
    }
    if (!options.bare && !options.config && !options.config_missing)
        options.config = desktop_default_config();
    return run_compositor(&options);
}

static void session_signals_ready(void *data, int fd, uint32_t mask) {
    struct tomoe *server = data;
    (void)mask;
    struct signalfd_siginfo info;
    while (read(fd, &info, sizeof(info)) == (ssize_t)sizeof(info)) {
        if (info.ssi_signo == SIGUSR1) {
            tomoe_panic(server);
            continue;
        }
        loop_state.quit = true;
        snprintf(loop_state.quit_reason, sizeof(loop_state.quit_reason),
            "it received %s from pid %u", info.ssi_signo == SIGTERM ? "SIGTERM" :
            info.ssi_signo == SIGINT ? "SIGINT" : "a signal", info.ssi_pid);
    }
}

static int session_signals_block(char *error, size_t error_size) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) {
        snprintf(error, error_size, "Cannot block SIGTERM, SIGINT, and SIGUSR1.");
        return -1;
    }
    return 0;
}

static int session_signals_start(struct tomoe *server, struct loop_source **watch, char *error,
        size_t error_size) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGUSR1);
    int fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd < 0) {
        snprintf(error, error_size, "Cannot create the signal descriptor.");
        return -1;
    }
    *watch = loop_watch_fd(server, fd, WL_EVENT_READABLE, session_signals_ready, server);
    if (!*watch) {
        close(fd);
        snprintf(error, error_size, "Cannot wake the event loop for SIGTERM and SIGINT.");
        return -1;
    }
    return fd;
}

static void prepend_path(const char *extra) {
    const char *path = getenv("PATH");
    char combined[PATH_MAX];
    snprintf(combined, sizeof(combined), "%s%s%s", extra, path && *path ? ":" : "",
        path && *path ? path : "");
    setenv("PATH", combined, 1);
}

static int resolve_backend(const struct cli_options *options, char *backend, size_t size,
        char *error, size_t error_size) {
    snprintf(backend, size, "%s", options->backend);
    if (!strcmp(backend, "auto") || !strcmp(backend, "nested")) {
        char display[256];
        if (!desktop_parent_wayland_display(display, sizeof(display))) {
            setenv("WAYLAND_DISPLAY", display, 1);
            snprintf(backend, size, "nested");
        } else if (!strcmp(backend, "auto")) {
            snprintf(backend, size, "drm");
        } else {
            const char *directory = getenv("XDG_RUNTIME_DIR");
            snprintf(error, error_size,
                "No live Wayland display found in %s. Set WAYLAND_DISPLAY for a custom "
                "socket, or use --backend headless or drm.", directory ? directory : "");
            return -1;
        }
    }
    if (strcmp(backend, "nested") && strcmp(backend, "headless") && strcmp(backend, "drm")) {
        snprintf(error, error_size, "Unknown backend: %s", backend);
        return -1;
    }
    return 0;
}

static int run_compositor(const struct cli_options *options) {
    char error[1024];
    char control_path[PATH_MAX], json_path[PATH_MAX];
    if (desktop_control_path(options->name, control_path, sizeof(control_path), error,
            sizeof(error)))
        return cli_error("%s", error);
    if (desktop_json_path(options->name, json_path, sizeof(json_path), error, sizeof(error)))
        return cli_error("%s", error);
    if (desktop_socket_answering(control_path))
        return cli_error("Another session is listening on %s.", control_path);
    if (session_signals_block(error, sizeof(error))) return cli_error("%s", error);
    if (*TOMOE_PATH_PREFIX) prepend_path(TOMOE_PATH_PREFIX);
    char backend[16];
    if (resolve_backend(options, backend, sizeof(backend), error, sizeof(error)))
        return cli_error("%s", error);
    tomoe_select_backend(backend);
    tomoe_log_open(options->name, backend);
    {
        struct timespec started;
        clock_gettime(CLOCK_MONOTONIC, &started);
        tomoe_started_ns = (uint64_t)started.tv_sec * 1000000000ull + (uint64_t)started.tv_nsec;
    }
    if (options->render_node) tomoe_select_render_node(options->render_node);
    if (options->drm_device) {
        char devices[PATH_MAX];
        if (desktop_primary_drm_devices(options->drm_device, devices, sizeof(devices), error,
                sizeof(error)))
            return cli_error("%s", error);
        tomoe_select_drm_devices(devices);
    }
    bool drm = !strcmp(backend, "drm");
    char runtime[PATH_MAX];
    if (desktop_runtime_directory(runtime, sizeof(runtime), error, sizeof(error)))
        return cli_error("%s", error);
    int cleared = 0;
    if (tomoe_service_run_begin(runtime, &cleared, error, sizeof(error)))
        return cli_error("%s", error);
    if (cleared)
        fprintf(stderr, "tomoe: cleared %d process(es) left by an earlier session\n", cleared);
    struct tomoe *server = tomoe_create(options->name);
    if (!server) {
        tomoe_service_run_end();
        return 1;
    }
    int status = 1;
    const char *stop_reason = "it could not start";
    int control_fd = -1, json_fd = -1;
    struct policy_link *policy = NULL;
    struct desktop_bus *bus = NULL;
    bool resources = false;
    bool session = false;
    int signal_fd = -1;
    struct loop_source *signal_watch = NULL;
    policy_register_primitives(server);
    resources_register_primitives(server);
    ui_layout_register_primitives(server);
    loop_register_primitives(server);
    signal_fd = session_signals_start(server, &signal_watch, error, sizeof(error));
    if (signal_fd < 0) {
        tomoe_log(LOG_ERROR, "tomoe: %s", error);
        goto done;
    }
    control_fd = desktop_listen_unix(control_path, 8, error, sizeof(error));
    if (control_fd < 0) {
        tomoe_log(LOG_ERROR, "tomoe: %s", error);
        goto done;
    }
    json_fd = desktop_listen_unix(json_path, 16, error, sizeof(error));
    if (json_fd < 0) {
        tomoe_log(LOG_ERROR, "tomoe: %s", error);
        goto done;
    }
    setenv("WAYLAND_DISPLAY", options->name, 1);
    setenv("TOMOE_SOCKET", json_path, 1);
    setenv("XDG_CURRENT_DESKTOP", "tomoe", 1);
    if (desktop_free_x_display(loop_state.xwayland_display,
            sizeof(loop_state.xwayland_display), error, sizeof(error))) {
        tomoe_log(LOG_ERROR, "tomoe: %s", error);
        goto done;
    }
    setenv("DISPLAY", loop_state.xwayland_display, 1);
    if (xwayland_start(server)) {
        tomoe_log(LOG_ERROR, "tomoe: cannot start the Xwayland bridge on %s",
            loop_state.xwayland_display);
        goto done;
    }
    bus = desktop_bus_start(server, options->name, error, sizeof(error));
    if (!bus && error[0])
        fprintf(stderr, "tomoe: session bus unavailable: %s\n", error);
    if (drm) {
        desktop_session_start();
        session = true;
    }
    if (resources_start(server))
        tomoe_log(LOG_ERROR, "tomoe: cannot start the native resources");
    resources = true;
    {
        struct policy_link_options link_options = {
            .config = options->config, .bare = options->bare, .watch = options->watch,
            .control_fd = control_fd, .json_fd = json_fd
        };
        policy = policy_link_start(server, &link_options);
        if (!policy) {
            tomoe_log(LOG_ERROR, "tomoe: cannot start tomoe-policy");
            goto done;
        }
    }
    while (!loop_state.quit) {
        int timeout = policy_events_pending(server) ? 0 : -1;
        int step = tomoe_step(server, timeout);
        if (step < 0) {
            tomoe_log(LOG_ERROR, "tomoe: native event loop failed");
            loop_state.failed = true;
            stop_reason = "the native event loop failed";
            break;
        }
        if (step > 0) {
            stop_reason = "its display backend ended";
            break;
        }
        tomoe_test_gestures(server);
        timing_turn_mark(STAGE_GESTURES);
        if (policy_events_pending(server)) policy_drain(server);
        timing_turn_mark(STAGE_POLICY);
        desktop_bus_service(bus);
        timing_turn_mark(STAGE_BUS);
        tomoe_log_tend();
        timing_turn_mark(STAGE_LOG);
        timing_turn_mark(STAGE_CONTROL);
        timing_turn_mark(STAGE_IPC);
        timing_turn_mark(STAGE_LISP_END);
    }
    status = loop_state.failed ? 1 : 0;
    if (loop_state.quit)
        stop_reason = loop_state.quit_reason[0] ? loop_state.quit_reason : "it was asked to quit";
done:
    tomoe_log_close(stop_reason);
    if (resources) resources_stop(server);
    tomoe_service_run_end();
    if (session) desktop_session_stop();
    desktop_bus_stop(bus);
    policy_link_stop(policy);
    if (control_fd >= 0) {
        close(control_fd);
        unlink(control_path);
    }
    if (json_fd >= 0) {
        close(json_fd);
        unlink(json_path);
    }
    if (signal_watch) loop_remove(signal_watch);
    if (signal_fd >= 0) close(signal_fd);
    tomoe_destroy(server);
    return status;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--warm-shaders")) {
        if (argc != 5 && argc != 6) return 1;
        alarm((unsigned)(TOMOE_SHADER_COPY_MS / 1000));
        return tomoe_warm_shaders(argv[2], argv[3], argv[4], argc == 6 ? argv[5] : NULL);
    }
    return run_cli(argc - 1, argv + 1);
}
