#include "sidecar.h"
#include "control.h"
#include "desktop-session.h"
#include "ipc.h"
#include "json.h"
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static int control_operation(const char *name, enum control_operation *operation) {
    static const struct {
        const char *name;
        enum control_operation operation;
    } operations[] = {
        { "inspect", CONTROL_INSPECT },
        { "reload", CONTROL_RELOAD },
        { "mount", CONTROL_MOUNT },
        { "unmount", CONTROL_UNMOUNT },
        { "event", CONTROL_EVENT },
        { "hit-test", CONTROL_HIT_TEST },
        { "frames", CONTROL_FRAMES },
        { "animation", CONTROL_ANIMATION },
        { "memory", CONTROL_MEMORY },
        { "timings", CONTROL_TIMINGS },
        { "quit", CONTROL_QUIT }
    };
    for (size_t i = 0; i < sizeof(operations) / sizeof(operations[0]); i++) {
        if (!strcmp(name, operations[i].name)) {
            *operation = operations[i].operation;
            return 0;
        }
    }
    return -1;
}

static int client_values_ready(void) {
    static bool ready;
    if (ready) return 0;
    if (lisp_init(64u << 20))
        return cli_error("Cannot initialise the Lisp runtime.");
    ready = true;
    return 0;
}

static int client_status(int code, const char *error) {
    if (!code) return 0;
    if (error && *error) return cli_error("%s", error);
    return code;
}

static int client_verb_allowed(const struct cli_options *options, const char *verb) {
    if (options->config || options->bare || strcmp(options->backend, "auto"))
        return cli_error("Server options cannot be combined with %s.", verb);
    return 0;
}

static const char *env_or(const char *name, const char *fallback) {
    const char *value = getenv(name);
    return (value && *value) ? value : fallback;
}

static bool parse_norm_integer(const char *text, long long *out) {
    char *end = NULL;
    long long value = strtoll(text, &end, 10);
    if (!end || *end != '\0' || value < 0 || value > 1000) return false;
    *out = value;
    return true;
}

static long long norm_to_logical(long long value, long long size) {
    return (value * size + 500) / 1000;
}

static bool window_reply_size(lisp_value reply, long long window, long long *width,
        long long *height, bool *found) {
    *found = false;
    if (!json_arrayp(reply)) return false;
    lisp_value items = json_second(reply);
    while (lisp_consp(items)) {
        lisp_value entry = lisp_car(items);
        items = lisp_cdr(items);
        lisp_value id = lisp_nil();
        if (!json_has(entry, "id", &id) || !lisp_intp(id) || lisp_get_int(id) != window)
            continue;
        *found = true;
        lisp_value value = lisp_nil();
        if (!json_has(entry, "logical_width", &value) || !lisp_intp(value) ||
                lisp_get_int(value) <= 0) return false;
        *width = lisp_get_int(value);
        if (!json_has(entry, "logical_height", &value) || !lisp_intp(value) ||
                lisp_get_int(value) <= 0) return false;
        *height = lisp_get_int(value);
        return true;
    }
    return false;
}

static int act_logical_size(const char *path, long long window, long long *width,
        long long *height, char *error, size_t error_size) {
    lisp_value reply = lisp_nil();
    int status = ipc_client_result(path, "windows", lisp_nil(), &reply, error, error_size);
    if (status) return status;
    bool found = false;
    if (window_reply_size(reply, window, width, height, &found)) return 0;
    if (!found) {
        snprintf(error, error_size, "window %lld is not mapped.", window);
        return 1;
    }
    const char *keys[3] = { "window", "path", "max_dim" };
    lisp_value values[3] = { lisp_int(window), lisp_cstring("/dev/null"), lisp_int(1) };
    reply = lisp_nil();
    status = ipc_client_result(path, "capture",
        json_build_object(3, keys, values), &reply, error, error_size);
    if (status) return status;
    lisp_value value = lisp_nil();
    if (!json_has(reply, "logical_width", &value) || !lisp_intp(value) ||
            lisp_get_int(value) <= 0) {
        snprintf(error, error_size, "cannot resolve the logical width of window %lld.", window);
        return 1;
    }
    *width = lisp_get_int(value);
    if (!json_has(reply, "logical_height", &value) || !lisp_intp(value) ||
            lisp_get_int(value) <= 0) {
        snprintf(error, error_size, "cannot resolve the logical height of window %lld.", window);
        return 1;
    }
    *height = lisp_get_int(value);
    return 0;
}

int policy_client(int argc, char **argv) {
    struct cli_options options = { .name = "tomoe-0", .backend = "auto", .watch = true };
    int index = 0;
    while (index < argc) {
        const char *option = argv[index++];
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
            const char *path = argv[index++];
            if (access(path, F_OK)) options.config_missing = true;
            else options.config = path;
        } else if (!strcmp(option, "--drm_device")) {
            if (index >= argc) return cli_error("--drm_device requires a value.");
            options.drm_device = argv[index++];
        } else if (!strcmp(option, "--render_node")) {
            if (index >= argc) return cli_error("--render_node requires a value.");
            options.render_node = argv[index++];
        } else if (!strncmp(option, "--test-", 7)) {
            continue;
        } else if (!strcmp(option, "--bare")) {
            options.bare = true;
        } else if (!strcmp(option, "--watch")) {
            options.watch = true;
        } else if (!strcmp(option, "--no-watch")) {
            options.watch = false;
        } else if (!strcmp(option, "msg")) {
            int status = client_verb_allowed(&options, "msg");
            if (status) return status;
            int remaining = argc - index;
            if (remaining < 1 || remaining > 2)
                return cli_error("msg requires METHOD and at most one JSON argument.");
            if (client_values_ready()) return 1;
            const char *method = argv[index++];
            lisp_value params = lisp_nil();
            if (index < argc) {
                char error[512];
                if (json_parse(argv[index], strlen(argv[index]), false, &params, error,
                        sizeof(error)))
                    return cli_error("%s", error);
                index++;
            }
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, method, params, error, sizeof(error)), error);
        } else if (!strcmp(option, "windows")) {
            int status = client_verb_allowed(&options, "windows");
            if (status) return status;
            if (index < argc) return cli_error("windows takes no arguments.");
            if (client_values_ready()) return 1;
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, "windows", lisp_nil(), error,
                sizeof(error)), error);
        } else if (!strcmp(option, "bindings")) {
            int status = client_verb_allowed(&options, "bindings");
            if (status) return status;
            if (index < argc) return cli_error("bindings takes no arguments.");
            if (client_values_ready()) return 1;
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, "bindings", lisp_nil(), error,
                sizeof(error)), error);
        } else if (!strcmp(option, "capture")) {
            int status = client_verb_allowed(&options, "capture");
            if (status) return status;
            if (client_values_ready()) return 1;
            const char *keys[4];
            lisp_value values[4];
            int count = 0;
            long long window = 0;
            const char *out_path = NULL;
            long long max_dim = 0;
            long long crop[4] = { 0, 0, 0, 0 };
            bool have_crop = false;
            while (index < argc) {
                const char *argument = argv[index++];
                if (!strcmp(argument, "--max-dim")) {
                    if (index >= argc) return cli_error("capture --max-dim requires a value.");
                    char *end = NULL;
                    max_dim = strtoll(argv[index++], &end, 10);
                    if (!end || *end != '\0' || max_dim < 0)
                        return cli_error("capture --max-dim requires a nonnegative number.");
                } else if (!strcmp(argument, "--crop")) {
                    if (argc - index < 4)
                        return cli_error("capture --crop requires X Y W H.");
                    for (int i = 0; i < 4; i++)
                        if (!parse_norm_integer(argv[index + i], &crop[i]))
                            return cli_error("capture --crop values must be integers 0..1000.");
                    if (crop[2] <= 0 || crop[3] <= 0 ||
                            crop[0] + crop[2] > 1000 || crop[1] + crop[3] > 1000)
                        return cli_error("capture --crop must fit inside the window.");
                    have_crop = true;
                    index += 4;
                } else if (!window) {
                    char *end = NULL;
                    window = strtoll(argument, &end, 10);
                    if (!end || *end != '\0' || window <= 0)
                        return cli_error("capture takes [WINDOW] [PATH] [--max-dim N] [--crop X Y W H].");
                } else if (!out_path) {
                    out_path = argument;
                } else {
                    return cli_error("capture takes [WINDOW] [PATH] [--max-dim N] [--crop X Y W H].");
                }
            }
            if (window) { keys[count] = "window"; values[count++] = lisp_int(window); }
            if (out_path) { keys[count] = "path"; values[count++] = lisp_cstring(out_path); }
            if (max_dim) { keys[count] = "max_dim"; values[count++] = lisp_int(max_dim); }
            if (have_crop) {
                lisp_value rect[4];
                for (int i = 0; i < 4; i++) rect[i] = lisp_int(crop[i]);
                keys[count] = "crop"; values[count++] = json_build_array(4, rect);
            }
            lisp_value params = count ? json_build_object(count, keys, values) : lisp_nil();
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            if (!have_crop)
                return client_status(ipc_client(path, "capture", params, error,
                    sizeof(error)), error);
            lisp_value reply = lisp_nil();
            int capture_status = ipc_client_result(path, "capture", params, &reply, error,
                sizeof(error));
            if (capture_status) return client_status(capture_status, error);
            lisp_value echo = lisp_nil();
            if (!json_has(reply, "crop", &echo)) {
                lisp_value written = lisp_nil();
                if (json_has(reply, "path", &written)) {
                    size_t length = 0;
                    const char *file = lisp_get_string(written, &length);
                    if (file && length) {
                        char *owned = strndup(file, length);
                        if (owned) {
                            unlink(owned);
                            free(owned);
                        }
                    }
                }
                return cli_error("this Tomoe does not support --crop; log out and back in to "
                    "load the new compositor");
            }
            char write_error[512];
            char *printed = json_write(reply, true, write_error, sizeof(write_error));
            if (!printed) return cli_error("%s", write_error);
            printf("%s\n", printed);
            free(printed);
            return 0;
        } else if (!strcmp(option, "lease")) {
            int status = client_verb_allowed(&options, "lease");
            if (status) return status;
            if (client_values_ready()) return 1;
            if (index >= argc) {
                char path[PATH_MAX], error[512];
                if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                        sizeof(path), error, sizeof(error)))
                    return cli_error("%s", error);
                return client_status(ipc_client(path, "lease_status", lisp_nil(), error,
                    sizeof(error)), error);
            }
            bool supervised = false;
            long long id = 0;
            const char *agent = env_or("TOMOE_AGENT_NAME", NULL);
            const char *color = env_or("TOMOE_AGENT_COLOR", NULL);
            const char *tip = env_or("TOMOE_AGENT_TIP", NULL);
            while (index < argc) {
                const char *arg = argv[index++];
                if (!strcmp(arg, "--supervised") || !strcmp(arg, "-s")) {
                    supervised = true;
                } else if (!strcmp(arg, "--agent")) {
                    if (index >= argc) return cli_error("lease --agent requires a name.");
                    agent = argv[index++];
                } else if (!strcmp(arg, "--color")) {
                    if (index >= argc) return cli_error("lease --color requires a hex colour.");
                    color = argv[index++];
                } else if (!strcmp(arg, "--tip")) {
                    if (index >= argc) return cli_error("lease --tip requires a hex colour.");
                    tip = argv[index++];
                } else if (!id) {
                    char *end = NULL;
                    id = strtoll(arg, &end, 10);
                    if (!end || *end != '\0' || id <= 0)
                        return cli_error("lease requires a positive WINDOW id, not %s.", arg);
                } else {
                    return cli_error("unexpected lease argument: %s", arg);
                }
            }
            if (!id) return cli_error("lease requires a WINDOW id.");
            const char *keys[5];
            lisp_value values[5];
            int count = 0;
            keys[count] = "window"; values[count++] = lisp_int(id);
            keys[count] = "supervised";
            values[count++] = supervised ? lisp_t() : lisp_keyword("JSON-FALSE");
            if (agent) { keys[count] = "agent"; values[count++] = lisp_cstring(agent); }
            if (color) { keys[count] = "color"; values[count++] = lisp_cstring(color); }
            if (tip) { keys[count] = "tip"; values[count++] = lisp_cstring(tip); }
            lisp_value params = json_build_object(count, keys, values);
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, "lease", params, error,
                sizeof(error)), error);
        } else if (!strcmp(option, "unlease")) {
            int status = client_verb_allowed(&options, "unlease");
            if (status) return status;
            if (client_values_ready()) return 1;
            const char *agent = env_or("TOMOE_AGENT_NAME", NULL);
            bool all = false;
            while (index < argc) {
                const char *argument = argv[index++];
                if (!strcmp(argument, "--all")) all = true;
                else if (!strcmp(argument, "--agent")) {
                    if (index >= argc) return cli_error("unlease --agent requires a name.");
                    agent = argv[index++];
                } else {
                    return cli_error("unlease takes [--agent NAME] [--all].");
                }
            }
            lisp_value params = lisp_nil();
            if (agent && !all) {
                const char *keys[1] = { "agent" };
                lisp_value values[1] = { lisp_cstring(agent) };
                params = json_build_object(1, keys, values);
            }
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, "unlease", params, error,
                sizeof(error)), error);
        } else if (!strcmp(option, "act")) {
            int status = client_verb_allowed(&options, "act");
            if (status) return status;
            if (client_values_ready()) return 1;
            const char *agent = env_or("TOMOE_AGENT_NAME", NULL);
            bool norm = false;
            int write = index;
            for (int read = index; read < argc; read++) {
                if (!strcmp(argv[read], "--agent")) {
                    if (++read >= argc) return cli_error("act --agent requires a name.");
                    agent = argv[read];
                } else if (!strcmp(argv[read], "--norm")) {
                    norm = true;
                } else {
                    argv[write++] = argv[read];
                }
            }
            argc = write;
            if (argc - index < 2)
                return cli_error("act requires WINDOW ACTION [ARGS...].");
            char *end = NULL;
            long long id = strtoll(argv[index++], &end, 10);
            if (!end || *end != '\0' || id <= 0)
                return cli_error("act requires a positive WINDOW id.");
            const char *verb = argv[index++];
            const char *action = !strcmp(verb, "double-click") ? "double_click" : verb;
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            bool pointer = !strcmp(action, "click") || !strcmp(action, "double_click") ||
                !strcmp(action, "move") || !strcmp(action, "scroll") || !strcmp(action, "drag");
            long long logical_width = 0, logical_height = 0;
            if (norm && pointer) {
                if (act_logical_size(path, id, &logical_width, &logical_height,
                        error, sizeof(error)))
                    return cli_error("%s", error);
            }
            const char *keys[12];
            lisp_value values[12];
            int count = 0;
            keys[count] = "window"; values[count++] = lisp_int(id);
            keys[count] = "action"; values[count++] = lisp_cstring(action);
            if (!strcmp(action, "click") || !strcmp(action, "double_click") ||
                    !strcmp(action, "move")) {
                if (argc - index < 2)
                    return cli_error("act %s requires X Y.", verb);
                if (norm) {
                    long long x, y;
                    if (!parse_norm_integer(argv[index], &x) ||
                            !parse_norm_integer(argv[index + 1], &y))
                        return cli_error("act --norm %s requires integer X Y in 0..1000.", verb);
                    index += 2;
                    keys[count] = "x";
                    values[count++] = lisp_int(norm_to_logical(x, logical_width));
                    keys[count] = "y";
                    values[count++] = lisp_int(norm_to_logical(y, logical_height));
                } else {
                    keys[count] = "x"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                    keys[count] = "y"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                }
                if (index < argc && strcmp(action, "move") != 0) {
                    keys[count] = "button"; values[count++] = lisp_cstring(argv[index++]);
                }
            } else if (!strcmp(action, "scroll")) {
                if (argc - index < 4)
                    return cli_error("act scroll requires X Y DX DY.");
                if (norm) {
                    long long x, y;
                    if (!parse_norm_integer(argv[index], &x) ||
                            !parse_norm_integer(argv[index + 1], &y))
                        return cli_error("act --norm scroll requires integer X Y in 0..1000.");
                    index += 2;
                    keys[count] = "x";
                    values[count++] = lisp_int(norm_to_logical(x, logical_width));
                    keys[count] = "y";
                    values[count++] = lisp_int(norm_to_logical(y, logical_height));
                } else {
                    keys[count] = "x"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                    keys[count] = "y"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                }
                keys[count] = "dx"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                keys[count] = "dy"; values[count++] = lisp_double(strtod(argv[index++], NULL));
            } else if (!strcmp(action, "drag")) {
                if (argc - index < 4)
                    return cli_error("act drag requires X1 Y1 X2 Y2 [STEPS] [BUTTON].");
                if (norm) {
                    long long x, y, tx, ty;
                    if (!parse_norm_integer(argv[index], &x) ||
                            !parse_norm_integer(argv[index + 1], &y) ||
                            !parse_norm_integer(argv[index + 2], &tx) ||
                            !parse_norm_integer(argv[index + 3], &ty))
                        return cli_error("act --norm drag requires integer coordinates in 0..1000.");
                    index += 4;
                    keys[count] = "x";
                    values[count++] = lisp_int(norm_to_logical(x, logical_width));
                    keys[count] = "y";
                    values[count++] = lisp_int(norm_to_logical(y, logical_height));
                    keys[count] = "dx";
                    values[count++] = lisp_int(norm_to_logical(tx, logical_width));
                    keys[count] = "dy";
                    values[count++] = lisp_int(norm_to_logical(ty, logical_height));
                } else {
                    keys[count] = "x"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                    keys[count] = "y"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                    keys[count] = "dx"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                    keys[count] = "dy"; values[count++] = lisp_double(strtod(argv[index++], NULL));
                }
                if (index < argc) {
                    char *send = NULL;
                    long long st = strtoll(argv[index], &send, 10);
                    if (send && *send == '\0' && st > 0) {
                        keys[count] = "count"; values[count++] = lisp_int(st);
                        index++;
                    }
                }
                if (index < argc) {
                    keys[count] = "button"; values[count++] = lisp_cstring(argv[index++]);
                }
            } else if (!strcmp(action, "type")) {
                if (index >= argc) return cli_error("act type requires TEXT.");
                keys[count] = "text"; values[count++] = lisp_cstring(argv[index++]);
            } else if (!strcmp(action, "key")) {
                if (index >= argc) return cli_error("act key requires CHORD.");
                keys[count] = "key"; values[count++] = lisp_cstring(argv[index++]);
            } else {
                return cli_error("unknown act action: %s", verb);
            }
            if (index < argc) return cli_error("unexpected act argument: %s", argv[index]);
            if (agent) { keys[count] = "agent"; values[count++] = lisp_cstring(agent); }
            lisp_value params = json_build_object(count, keys, values);
            return client_status(ipc_client(path, "act", params, error,
                sizeof(error)), error);
        } else if (!strcmp(option, "status") || !strcmp(option, "lease_status")) {
            int status = client_verb_allowed(&options, "status");
            if (status) return status;
            if (client_values_ready()) return 1;
            const char *agent = env_or("TOMOE_AGENT_NAME", NULL);
            if (index < argc) {
                if (strcmp(argv[index], "--agent") || index + 1 >= argc)
                    return cli_error("status takes [--agent NAME].");
                agent = argv[index + 1];
                index += 2;
            }
            if (index < argc) return cli_error("status takes [--agent NAME].");
            lisp_value params = lisp_nil();
            if (agent) {
                const char *keys[1] = { "agent" };
                lisp_value values[1] = { lisp_cstring(agent) };
                params = json_build_object(1, keys, values);
            }
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, "lease_status", params, error,
                sizeof(error)), error);
        } else if (!strcmp(option, "commands")) {
            int status = client_verb_allowed(&options, "commands");
            if (status) return status;
            if (index < argc) return cli_error("commands takes no arguments.");
            if (client_values_ready()) return 1;
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, "commands", lisp_nil(), error,
                sizeof(error)), error);
        } else if (!strcmp(option, "command")) {
            int status = client_verb_allowed(&options, "command");
            if (status) return status;
            if (index >= argc) return cli_error("command requires a NAME.");
            if (client_values_ready()) return 1;
            const char *command = argv[index++];
            int pairs = argc - index;
            const char **keys = pairs ? calloc((size_t)pairs, sizeof(*keys)) : NULL;
            lisp_value *values = pairs ? calloc((size_t)pairs, sizeof(*values)) : NULL;
            if (pairs && (!keys || !values)) {
                free(keys);
                free(values);
                return cli_error("Cannot allocate the command arguments.");
            }
            for (int i = 0; i < pairs; i++) {
                const char *argument = argv[index + i];
                const char *equals = strchr(argument, '=');
                if (!equals || equals == argument) {
                    free(keys);
                    free(values);
                    return cli_error("command arguments are NAME=VALUE, not %s.", argument);
                }
                size_t length = (size_t)(equals - argument);
                char *key = malloc(length + 1);
                if (!key) {
                    free(keys);
                    free(values);
                    return cli_error("Cannot allocate the command arguments.");
                }
                memcpy(key, argument, length);
                key[length] = '\0';
                keys[i] = key;
                values[i] = lisp_cstring(equals + 1);
            }
            lisp_value arguments = json_build_object(pairs, keys, values);
            for (int i = 0; i < pairs; i++) free((void *)keys[i]);
            free(keys);
            free(values);
            const char *request_keys[2] = { "name", "arguments" };
            lisp_value request_values[2] = { lisp_cstring(command), arguments };
            lisp_value params = json_build_object(2, request_keys, request_values);
            char path[PATH_MAX], error[512];
            if (desktop_json_client_path(options.explicit_name ? options.name : NULL, path,
                    sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(ipc_client(path, "command", params, error, sizeof(error)),
                error);
        } else {
            enum control_operation operation;
            if (control_operation(option, &operation)) {
                return cli_error("Unknown option or command: %s", option);
            }
            int status = client_verb_allowed(&options, "a control command");
            if (status) return status;
            if (client_values_ready()) return 1;
            char path[PATH_MAX], error[512];
            if (desktop_control_path(options.name, path, sizeof(path), error, sizeof(error)))
                return cli_error("%s", error);
            return client_status(control_client(path, operation, argc - index, argv + index,
                error, sizeof(error)), error);
        }
    }
    return cli_error("No command given.");
}
