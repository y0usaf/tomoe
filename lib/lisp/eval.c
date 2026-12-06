#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <math.h>

#include "lisp-internal.h"

static char g_error[1024];
static const char *g_file;
static int g_line;
static lisp_value escape_condition;
static lisp_value escape_name;
static lisp_value escape_values[LISP_MAX_MV];
static int escape_count;
static bool ctl_ready;

const char *lisp_error_message(void)
{
    return g_error;
}

void lisp_set_error_location(const char *file, int line)
{
    g_file = file;
    g_line = line;
}

void lisp_clear_location(void)
{
    g_file = NULL;
    g_line = 0;
}

bool lisp_loading(void)
{
    return lisp.load_depth > 0;
}

lisp_value make_condition(const char *message)
{
    return make_condition_obj(message);
}

lisp_value condition_message(lisp_value condition)
{
    if (TYPE(condition) == LT_CONDITION)
        return PTR(condition, lisp_condition)->message;
    return make_string_len("unknown error", 13);
}

_Noreturn void lisp_oom(void)
{
    if (g_file)
        snprintf(g_error, sizeof(g_error), "%s:%d: lisp heap limit reached", g_file, g_line);
    else
        snprintf(g_error, sizeof(g_error), "lisp heap limit reached");
    uint64_t gen_used = 0;
    for (struct lisp_region *gen = lisp.generations; gen; gen = gen->next)
        gen_used += gen->used;
    fprintf(stderr, "tomoe: %s (hook %s heap %llu generation %llu arena %llu limit %llu)\n",
        g_error, lisp.current_hook ? lisp.current_hook : "-",
        (unsigned long long)lisp.heap_used, (unsigned long long)gen_used,
        (unsigned long long)(lisp.cur_region ? lisp.cur_region->used : 0),
        (unsigned long long)lisp.region_limit);
    lisp.budget_failures++;
    throw_error_value(lisp.oom_condition);
}

_Noreturn void lisp_signal_error(const char *msg)
{
    snprintf(g_error, sizeof(g_error), "%s", msg);
    throw_error_value(make_condition(g_error));
}

_Noreturn void lisp_error(const char *format, ...)
{
    char message[900];
    va_list ap;
    va_start(ap, format);
    vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);
    lisp_value vm_name = lisp_vm_current_name();
    if (symbolp(vm_name) && !nilp(vm_name)) {
        size_t used = strlen(message);
        snprintf(message + used, sizeof(message) - used, " (in %s)", SYM(vm_name)->name);
    } else {
        for (int i = lisp.ctl_top - 1; i >= 0; i--) {
            if (lisp.ctl[i].kind == CTL_BLOCK && symbolp(lisp.ctl[i].name) && !nilp(lisp.ctl[i].name)) {
                size_t used = strlen(message);
                snprintf(message + used, sizeof(message) - used, " (in %s)", SYM(lisp.ctl[i].name)->name);
                break;
            }
        }
    }
    if (g_file)
        snprintf(g_error, sizeof(g_error), "%s:%d: %s", g_file, g_line, message);
    else
        snprintf(g_error, sizeof(g_error), "%s", message);
    throw_error_value(make_condition(g_error));
}

int push_ctl(int kind)
{
    if (lisp.ctl_top >= LISP_MAX_CTL)
        lisp_error("control nesting too deep");
    int index = lisp.ctl_top++;
    if (kind == CTL_TOP)
        ctl_ready = true;
    struct lisp_ctl *entry = &lisp.ctl[index];
    entry->kind = (uint8_t)kind;
    entry->armed = true;
    entry->vm_sp = lisp_vm_sp_get();
    entry->vm_fp = lisp_vm_fp_get();
    entry->name = NIL_VAL;
    entry->sym = NULL;
    return index;
}

void pop_ctl(int index)
{
    lisp.ctl_top = index;
}

static void restore_pending(void)
{
    lisp_value saved_condition = escape_condition;
    lisp_value saved_name = escape_name;
    int saved_count = escape_count;
    lisp_value saved_values[LISP_MAX_MV];
    memcpy(saved_values, escape_values, sizeof(saved_values));
    lisp_value form = lisp.ctl[lisp.ctl_top].form;
    (void)apply_fast(form, 0, NULL);
    escape_condition = saved_condition;
    escape_name = saved_name;
    escape_count = saved_count;
    memcpy(escape_values, saved_values, sizeof(saved_values));
}

_Noreturn void unwind_to(int index)
{
    while (lisp.ctl_top > index + 1) {
        int at = lisp.ctl_top - 1;
        struct lisp_ctl *entry = &lisp.ctl[at];
        if (entry->kind == CTL_CLEANUP) {
            lisp.ctl_top = at;
            lisp_vm_sp_set(entry->vm_sp);
            lisp_vm_fp_set(entry->vm_fp);
            restore_pending();
        } else if (entry->kind == CTL_DYNBIND) {
            lisp.ctl_top = at;
            if (entry->sym)
                entry->sym->value = entry->old;
        } else {
            lisp.ctl_top = at;
        }
    }
    lisp.ctl_top = index;
    if (!ctl_ready || index < 0 || index >= LISP_MAX_CTL)
        abort();
    lisp_compile_cleanup(index);
    lisp_vm_sp_set(lisp.ctl[index].vm_sp);
    lisp_vm_fp_set(lisp.ctl[index].vm_fp);
    longjmp(lisp.ctl[index].jb, 1);
}

_Noreturn void throw_error_value(lisp_value condition)
{
    escape_condition = condition;
    escape_count = 0;
    escape_name = NIL_VAL;
    int target = -1;
    for (int i = lisp.ctl_top - 1; i >= 0; i--) {
        int kind = lisp.ctl[i].kind;
        if (kind == CTL_CATCH || kind == CTL_TOP) {
            target = i;
            break;
        }
    }
    if (target < 0) {
        fprintf(stderr, "tomoe lisp: unhandled error: %s\n", g_error);
        abort();
    }
    unwind_to(target);
}

_Noreturn void throw_return(lisp_value name, int count, lisp_value *values)
{
    escape_name = name;
    escape_count = count > LISP_MAX_MV ? LISP_MAX_MV : count;
    for (int i = 0; i < escape_count; i++)
        escape_values[i] = values[i];
    int target = -1;
    for (int i = lisp.ctl_top - 1; i >= 0; i--) {
        if (lisp.ctl[i].kind == CTL_BLOCK && lisp.ctl[i].armed && eql_value(lisp.ctl[i].name, name)) {
            target = i;
            break;
        }
    }
    if (target < 0)
        lisp_error("RETURN-FROM: no block named %s", symbolp(name) ? SYM(name)->name : "?");
    unwind_to(target);
}

void check_steps_slow(void)
{
    if (lisp.steps_limit && lisp.steps > lisp.steps_limit) {
        lisp.budget_failures++;
        snprintf(g_error, sizeof(g_error), "evaluation budget exceeded");
        throw_error_value(make_condition(g_error));
    }
    if ((lisp.steps & 1023u) == 0 && lisp.deadline_at && lisp_cpu_ns() > lisp.deadline_at) {
        lisp.budget_failures++;
        snprintf(g_error, sizeof(g_error), "evaluation deadline exceeded");
        throw_error_value(make_condition(g_error));
    }
}

lisp_value make_builtin(lisp_primitive fn, const char *name, int min_args, int max_args)
{
    struct lisp_function *out = heap_alloc_in(&lisp.system, sizeof(*out));
    memset(out, 0, sizeof(*out));
    out->h.type = LT_FUNCTION;
    out->h.size = sizeof(*out);
    out->kind = FN_BUILTIN;
    out->min_args = (int16_t)min_args;
    out->max_args = (int16_t)max_args;
    out->fn = fn;
    out->name = name;
    out->name_len = name ? (uint32_t)strlen(name) : 0;
    out->self_name = NIL_VAL;
    out->params = NIL_VAL;
    out->body = NIL_VAL;
    out->gen = NULL;
    return VAL(out);
}

lisp_value make_closure(lisp_value params, lisp_value body, lisp_value name)
{
    struct lisp_function *out = heap_alloc(sizeof(*out));
    memset(out, 0, sizeof(*out));
    out->h.type = LT_FUNCTION;
    out->h.size = sizeof(*out);
    out->kind = FN_CLOSURE;
    out->params = params;
    out->body = body;
    out->self_name = name;
    out->gen = lisp.cur_region && lisp.cur_region->kind == REG_GENERATION ? lisp.cur_region : NULL;
    return VAL(out);
}

static bool dynamically_bound(struct lisp_symbol *sym)
{
    for (int i = lisp.ctl_top; i-- > 0;)
        if (lisp.ctl[i].kind == CTL_DYNBIND && lisp.ctl[i].sym == sym)
            return true;
    return false;
}

static void check_global_store(lisp_value sym, lisp_value value)
{
    if (lisp_loading() || lisp.call_depth == 0)
        return;
    if (SYM(sym)->package != PKG_TOMOE)
        lisp_error("cannot assign global %s while handling an event; keep what must outlast it in the extension's state", SYM(sym)->name);
    struct lisp_region *region = heap_region_of((void *)(uintptr_t)value);
    if (region && region->kind == REG_ARENA)
        lisp_error("arena value escapes into %s", SYM(sym)->name);
}

lisp_value variable_value(lisp_value sym)
{
    if (TYPE(sym) != LT_SYMBOL)
        lisp_error("not a variable name");
    if (SYM(sym) == lisp.sym_t || SYM(sym) == lisp.sym_nil || (SYM(sym)->h.flags & SYM_KEYWORD))
        return sym;
    if (SYM(sym)->value == VAL(lisp.sym_unbound))
        lisp_error("undefined variable %s", SYM(sym)->name);
    return SYM(sym)->value;
}

void set_variable(lisp_value sym, lisp_value value)
{
    if (TYPE(sym) != LT_SYMBOL)
        lisp_error("not a variable name");
    if (SYM(sym)->h.flags & (SYM_CONSTANT | SYM_KEYWORD))
        lisp_error("cannot assign to constant %s", SYM(sym)->name);
    if (!(SYM(sym)->h.flags & SYM_SPECIAL) || !dynamically_bound(SYM(sym)))
        check_global_store(sym, value);
    SYM(sym)->value = value;
}

lisp_value apply_closure(struct lisp_function *fn, int argc, lisp_value *argv)
{
    return lisp_vm_apply(fn, argc, argv);
}

lisp_value apply_function(lisp_value fn, int argc, lisp_value *argv)
{
    if (symbolp(fn)) {
        if (nilp(SYM(fn)->function))
            lisp_error("undefined function %s", SYM(fn)->name);
        fn = SYM(fn)->function;
    }
    if (TYPE(fn) != LT_FUNCTION)
        lisp_error("not a function");
    struct lisp_function *f = PTR(fn, lisp_function);
    check_steps();
    if (f->kind == FN_BUILTIN) {
        if (argc < f->min_args || (f->max_args >= 0 && argc > f->max_args))
            lisp_error("%s: wrong number of arguments (%d)", f->name ? f->name : "function", argc);
        lisp.mv_count = 0;
        lisp_value result = f->fn(argc, argv);
        if (lisp.mv_count == 0 || lisp.mv[0] != result)
            mv_return1(result);
        return lisp.mv[0];
    }
    return apply_closure(f, argc, argv);
}

lisp_value eval_unwind_thunk(lisp_value body_fn, lisp_value cleanup_fn)
{
    int ctl = push_ctl(CTL_CLEANUP);
    lisp.ctl[ctl].form = cleanup_fn;
    lisp_value result = apply_fast(body_fn, 0, NULL);
    lisp.ctl_top = ctl;
    int count = lisp.mv_count;
    lisp_value saved[LISP_MAX_MV];
    for (int i = 0; i < count && i < LISP_MAX_MV; i++)
        saved[i] = lisp.mv[i];
    apply_fast(cleanup_fn, 0, NULL);
    lisp.mv_count = count;
    for (int i = 0; i < count && i < LISP_MAX_MV; i++)
        lisp.mv[i] = saved[i];
    return result;
}

lisp_value eval_ignore_errors_thunk(lisp_value body_fn)
{
    int ctl = push_ctl(CTL_CATCH);
    if (setjmp(lisp.ctl[ctl].jb) != 0) {
        lisp.ctl_top = ctl;
        lisp_value condition = escape_condition;
        mv_return2(NIL_VAL, condition);
        return NIL_VAL;
    }
    lisp_value result = apply_fast(body_fn, 0, NULL);
    lisp.ctl_top = ctl;
    return result;
}

lisp_value eval_handler_case_thunk(lisp_value body_fn, lisp_value handler_fn)
{
    int ctl = push_ctl(CTL_CATCH);
    if (setjmp(lisp.ctl[ctl].jb) != 0) {
        lisp.ctl_top = ctl;
        lisp_value condition = escape_condition;
        if (!nilp(handler_fn))
            return apply_fast(handler_fn, 1, &condition);
        throw_error_value(condition);
    }
    lisp_value result = apply_fast(body_fn, 0, NULL);
    lisp.ctl_top = ctl;
    return result;
}

lisp_value eval_block_thunk(lisp_value name, lisp_value body_fn)
{
    int ctl = push_ctl(CTL_BLOCK);
    lisp.ctl[ctl].name = name;
    if (setjmp(lisp.ctl[ctl].jb) != 0) {
        lisp.ctl_top = ctl;
        int count = escape_count > 0 ? escape_count : 1;
        lisp.mv_count = count;
        for (int i = 0; i < count; i++)
            lisp.mv[i] = i < escape_count ? escape_values[i] : NIL_VAL;
        return lisp.mv[0];
    }
    lisp_value result = apply_fast(body_fn, 0, NULL);
    lisp.ctl_top = ctl;
    return result;
}

void restore_dynamic_to(int ctl_index)
{
    while (lisp.ctl_top > ctl_index) {
        int at = lisp.ctl_top - 1;
        struct lisp_ctl *entry = &lisp.ctl[at];
        if (entry->kind == CTL_DYNBIND && entry->sym)
            entry->sym->value = entry->old;
        lisp.ctl_top = at;
    }
}

bool case_match(lisp_value key, lisp_value spec)
{
    if (consp(spec)) {
        while (consp(spec)) {
            if (eql_value(key, CAR(spec)))
                return true;
            spec = CDR(spec);
        }
        return false;
    }
    return eql_value(key, spec);
}

static lisp_value sym_define_extension;

void lisp_eval_symbols_init(void)
{
    sym_define_extension = VAL(symbol_intern_c(PKG_TOMOE, "%DEFINE-EXTENSION"));
}

lisp_value eval_defun_form(lisp_value name, lisp_value fn, bool is_macro)
{
    if (is_macro) {
        lisp_mark_builtin_redefined(SYM(name));
        SYM(name)->function = fn;
        SYM(name)->h.flags |= SYM_MACRO;
        if (SYM(name)->package == PKG_TOMOE)
            SYM(name)->h.flags |= SYM_VISIBLE;
    } else {
        symbol_defun(SYM(name), fn);
    }
    mv_return1(name);
    return name;
}

lisp_value eval_defvar_form(lisp_value name, lisp_value val, bool force)
{
    if (force || (SYM(name)->value == VAL(lisp.sym_unbound) && val != VAL(lisp.sym_unbound))) {
        if (!dynamically_bound(SYM(name)))
            check_global_store(name, val);
        SYM(name)->value = val;
    }
    symbol_make_special(SYM(name));
    mv_return1(name);
    return name;
}

lisp_value eval_in_package(lisp_value target)
{
    const char *name = symbolp(target) ? SYM(target)->name :
                       stringp(target) ? PTR(target, lisp_string)->data : NULL;
    if (!name)
        lisp_error("in-package needs a package name");
    if (lisp.cur_package < LISP_MAX_PACKAGES && lisp.packages[lisp.cur_package].used) {
        const char *current = lisp.packages[lisp.cur_package].name;
        const char *nickname = lisp.packages[lisp.cur_package].nickname;
        if (strcmp(name, current) == 0 || (nickname[0] && strcmp(name, nickname) == 0))
            return NIL_VAL;
        if (strcmp(name, "TOMOE-USER") == 0 &&
                lisp.cur_package != PKG_TOMOE && lisp.cur_package != PKG_KEYWORD)
            return NIL_VAL;
        if (lisp.cur_package == PKG_TOMOE && strcmp(name, "TOMOE") == 0)
            return NIL_VAL;
    }
    lisp_error("in-package %s is not supported", name);
}

lisp_value eval_define_extension_call(lisp_value name, lisp_value reads, lisp_value state, lisp_value fn, lisp_value admission)
{
    struct lisp_symbol *register_sym = SYM(sym_define_extension);
    if (nilp(register_sym->function))
        lisp_error("%s", "%DEFINE-EXTENSION is not defined");
    lisp_value argv[5] = { name, reads, state, fn, admission };
    mv_return1(NIL_VAL);
    return apply_function(register_sym->function, 5, argv);
}

static bool named(const struct lisp_symbol *sym, const char *name, uint32_t len)
{
    return sym->name_len == len && memcmp(sym->name, name, len) == 0;
}

#define NAMED(sym, literal) named((sym), literal, sizeof(literal) - 1)

static bool type_bound(lisp_value spec, lisp_value value, bool lower)
{
    if (symbolp(spec) && NAMED(SYM(spec), "*"))
        return true;
    bool ok = true;
    int cmp = number_compare(value, spec, &ok);
    if (!ok)
        return false;
    return lower ? cmp >= 0 : cmp <= 0;
}

bool lisp_type_check(lisp_value value, lisp_value type)
{
    if (symbolp(type)) {
        const struct lisp_symbol *name = SYM(type);
        if (NAMED(name, "INTEGER"))
            return intp(value);
        if (NAMED(name, "FIXNUM"))
            return intp(value);
        if (NAMED(name, "BOOLEAN"))
            return value == T_VAL || nilp(value);
        if (NAMED(name, "STRING"))
            return stringp(value);
        if (NAMED(name, "NUMBER"))
            return numberp(value);
        if (NAMED(name, "REAL"))
            return numberp(value);
        if (NAMED(name, "RATIO"))
            return ratiop(value);
        if (NAMED(name, "DOUBLE-FLOAT"))
            return doublep(value);
        if (NAMED(name, "FUNCTION"))
            return functionp(value);
        if (NAMED(name, "NULL"))
            return nilp(value);
        if (NAMED(name, "LIST"))
            return nilp(value) || consp(value);
        if (NAMED(name, "CONS"))
            return consp(value);
        if (NAMED(name, "SYMBOL"))
            return symbolp(value);
        if (NAMED(name, "KEYWORD"))
            return symbol_is_keyword(value);
        if (NAMED(name, "CHARACTER"))
            return charp(value);
        if (NAMED(name, "VECTOR"))
            return false;
        return true;
    }
    if (!consp(type))
        return true;
    lisp_value head = CAR(type);
    if (!symbolp(head))
        return true;
    const struct lisp_symbol *op = SYM(head);
    if (NAMED(op, "INTEGER") || NAMED(op, "REAL")) {
        if (!numberp(value))
            return false;
        if (NAMED(op, "INTEGER") && !intp(value))
            return false;
        if (consp(CDR(type)) && !type_bound(CAR(CDR(type)), value, true))
            return false;
        if (consp(CDR(CDR(type))) && !type_bound(CAR(CDR(CDR(type))), value, false))
            return false;
        return true;
    }
    if (NAMED(op, "AND")) {
        lisp_value p = CDR(type);
        while (consp(p)) {
            if (!lisp_type_check(value, CAR(p)))
                return false;
            p = CDR(p);
        }
        return true;
    }
    if (NAMED(op, "OR")) {
        lisp_value p = CDR(type);
        while (consp(p)) {
            if (lisp_type_check(value, CAR(p)))
                return true;
            p = CDR(p);
        }
        return false;
    }
    if (NAMED(op, "NOT"))
        return !lisp_type_check(value, CAR(CDR(type)));
    if (NAMED(op, "SATISFIES")) {
        lisp_value fn = CAR(CDR(type));
        lisp_value fn_value = symbolp(fn) ? fn : (nilp(fn) ? NIL_VAL : eval(fn));
        lisp_value args[1] = { value };
        return truthy(apply_function(fn_value, 1, args));
    }
    if (NAMED(op, "MEMBER")) {
        lisp_value p = CDR(type);
        while (consp(p)) {
            if (eql_value(value, CAR(p)))
                return true;
            p = CDR(p);
        }
        return false;
    }
    if (NAMED(op, "EQL"))
        return eql_value(value, CAR(CDR(type)));
    return true;
}


lisp_value eval(lisp_value form)
{
    check_steps();
    if (symbolp(form)) {
        lisp_value v = variable_value(form);
        mv_return1(v);
        return v;
    }
    if (!consp(form)) {
        mv_return1(form);
        return form;
    }
    lisp_value head = CAR(form);
    if (symbolp(head)) {
        lisp_value args = CDR(form);
        switch (SYM(head)->special_id) {
        case SF_QUOTE: {
            lisp_value v = CAR(args);
            mv_return1(v);
            return v;
        }
        case SF_DECLARE:
        case SF_DECLAIM:
            mv_return1(NIL_VAL);
            return NIL_VAL;
        case SF_IN_PACKAGE:
            mv_return1(NIL_VAL);
            return eval_in_package(CAR(args));
        case SF_PROGN: {
            lisp_value res = NIL_VAL;
            mv_return1(NIL_VAL);
            for (lisp_value p = args; consp(p); p = CDR(p))
                res = eval(CAR(p));
            return res;
        }
        case SF_DEFUN:
        case SF_DEFMACRO: {
            lisp_value name = CAR(args);
            lisp_value fn = make_closure(CAR(CDR(args)), CDR(CDR(args)), name);
            return eval_defun_form(name, fn, SYM(head)->special_id == SF_DEFMACRO);
        }
        case SF_DEFPARAMETER: {
            lisp_value name = CAR(args);
            lisp_value init = eval(CAR(CDR(args)));
            return eval_defvar_form(name, init, true);
        }
        case SF_DEFVAR: {
            lisp_value name = CAR(args);
            lisp_value init = VAL(lisp.sym_unbound);
            if (SYM(name)->value == VAL(lisp.sym_unbound) && consp(CDR(args)))
                init = eval(CAR(CDR(args)));
            return eval_defvar_form(name, init, false);
        }
        case SF_DEFINE_EXTENSION: {
            lisp_value name = eval(CAR(args));
            lisp_value options = CAR(CDR(args));
            lisp_value ll = CAR(CDR(CDR(args)));
            lisp_value body = CDR(CDR(CDR(args)));
            lisp_value reads = NIL_VAL, state = NIL_VAL, admission = NIL_VAL;
            for (lisp_value opt = options; consp(opt) && consp(CDR(opt)); opt = CDR(CDR(opt))) {
                lisp_value key = CAR(opt), val = CAR(CDR(opt));
                if (lisp_eq_keyword(key, "READS")) reads = val;
                else if (lisp_eq_keyword(key, "STATE")) state = eval(val);
                else if (lisp_eq_keyword(key, "ADMISSION")) admission = eval(val);
            }
            lisp_value fn = make_closure(ll, body, NIL_VAL);
            return eval_define_extension_call(name, reads, state, fn, admission);
        }
        case SF_NONE:
            if (!(SYM(head)->h.flags & SYM_MACRO) && !nilp(SYM(head)->function)) {
                int n = 0;
                lisp_value p = args;
                while (consp(p) && n <= 32) { n++; p = CDR(p); }
                if (nilp(p) && n <= 32) {
                    lisp_value argv[32];
                    int i = 0;
                    for (p = args; consp(p); p = CDR(p))
                        argv[i++] = eval(CAR(p));
                    return apply_fast(SYM(head)->function, i, argv);
                }
            }
            break;
        default:
            break;
        }
    }
    return lisp_eval_compiled(form);
}

lisp_value lisp_analyse_and_eval(lisp_value form)
{
    lisp_analyse_form(form, NIL_VAL, NIL_VAL);
    return eval(form);
}

lisp_value lisp_escape_condition(void)
{
    return escape_condition;
}

int lisp_escape_count(void)
{
    return escape_count;
}

const lisp_value *lisp_escape_values_ptr(void)
{
    return escape_values;
}

void lisp_set_limits(uint64_t steps, uint64_t deadline_ns)
{
    lisp.pending_steps = steps;
    lisp.pending_deadline_ns = deadline_ns;
}

void lisp_end_turn(void)
{
    if (lisp.call_depth == 0) {
        heap_arena_reset();
        heap_reclaim_dropped();
    }
    lisp.steps_total_last = lisp.steps;
}

static lisp_value lookup_hook(const char *function)
{
    const char *sep = strstr(function, "::");
    uint32_t package = PKG_TOMOE;
    const char *name = function;
    if (sep) {
        size_t plen = (size_t)(sep - function);
        if (plen == 9 && strncmp(function, "KEYWORD", 7) == 0)
            package = PKG_KEYWORD;
        else if (plen == 10 && strncmp(function, "TOMOE-USER", 10) == 0)
            package = PKG_TOMOE_USER;
        name = sep + 2;
    }
    struct lisp_symbol *sym = symbol_find(package, name, strlen(name));
    if (!sym)
        return NIL_VAL;
    return sym->function;
}

int lisp_call(const char *function, int argc, const lisp_value *argv, lisp_value *result,
    char *error, size_t error_size)
{
    if (result)
        *result = NIL_VAL;
    if (!lisp.initialised) {
        if (error && error_size)
            snprintf(error, error_size, "lisp runtime not initialised");
        return -1;
    }
    if (lisp.call_depth > 0) {
        if (error && error_size)
            snprintf(error, error_size, "nested lisp call");
        return -1;
    }
    lisp_value fn = lookup_hook(function);
    lisp.current_hook = function;
    if (nilp(fn)) {
        if (error && error_size)
            snprintf(error, error_size, "undefined lisp hook %s", function);
        return -1;
    }
    lisp.steps = 0;
    lisp.limited_depth = 0;
    lisp.steps_limit = lisp.pending_steps;
    lisp.deadline_at = lisp.pending_deadline_ns ? lisp_cpu_ns() + lisp.pending_deadline_ns : 0;
    lisp.call_depth++;
    struct lisp_region *saved_region = lisp.cur_region;
    lisp.cur_region = &lisp.arena;
    int index = push_ctl(CTL_TOP);
    bool ok = true;
    if (setjmp(lisp.ctl[index].jb) != 0) {
        lisp.ctl_top = index;
        ok = false;
    } else {
        lisp.mv_count = 0;
        lisp_value value = apply_function(fn, argc, (lisp_value *)argv);
        if (result)
            *result = value;
        lisp.ctl_top = index;
    }
    pop_ctl(index);
    lisp.call_depth--;
    lisp.cur_region = saved_region;
    lisp.steps_total_last = lisp.steps;
    lisp.deadline_at = 0;
    lisp.steps_limit = 0;
    lisp.current_hook = NULL;
    if (!ok) {
        if (error && error_size) {
            lisp_value message = condition_message(lisp_escape_condition());
            size_t length = 0;
            const char *text = lisp_get_string(message, &length);
            if (text && length)
                snprintf(error, error_size, "%.*s", (int)length, text);
            else
                snprintf(error, error_size, "%s", lisp_error_message());
        }
        lisp_clear_location();
        return -1;
    }
    lisp_clear_location();
    return 0;
}

