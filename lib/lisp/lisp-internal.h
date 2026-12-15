#ifndef TOMOE_LISP_INTERNAL_H
#define TOMOE_LISP_INTERNAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>

#include "lisp.h"

enum lisp_type {
    LT_SYMBOL = 1,
    LT_CONS,
    LT_INT,
    LT_RATIO,
    LT_DOUBLE,
    LT_CHAR,
    LT_STRING,
    LT_FUNCTION,
    LT_FRAME,
    LT_HASHTABLE,
    LT_CONDITION
};

enum lisp_fn_kind {
    FN_BUILTIN = 1,
    FN_CLOSURE
};

enum lisp_region_kind {
    REG_ARENA = 1,
    REG_GENERATION,
    REG_PERSISTENT
};

enum lisp_package_id {
    PKG_SYSTEM = 0,
    PKG_KEYWORD = 1,
    PKG_TOMOE = 2,
    PKG_TOMOE_USER = 3
};

enum lisp_symbol_flags {
    SYM_KEYWORD = 1u << 0,
    SYM_SPECIAL = 1u << 1,
    SYM_MACRO = 1u << 2,
    SYM_VISIBLE = 1u << 3,
    SYM_UNINTERNED = 1u << 4,
    SYM_CONSTANT = 1u << 5,
};

enum lisp_binding_kind {
    BIND_VAR = 0,
    BIND_FUNC = 1
};

enum lisp_special_id {
    SF_NONE = 0,
    SF_QUOTE,
    SF_FUNCTION,
    SF_IF,
    SF_PROGN,
    SF_LET,
    SF_LET_STAR,
    SF_SETQ,
    SF_FLET,
    SF_LABELS,
    SF_LAMBDA,
    SF_BLOCK,
    SF_RETURN_FROM,
    SF_RETURN,
    SF_MULTIPLE_VALUE_BIND,
    SF_MULTIPLE_VALUE_SETQ,
    SF_DECLARE,
    SF_DECLAIM,
    SF_DEFUN,
    SF_DEFPARAMETER,
    SF_DEFVAR,
    SF_DEFMACRO,
    SF_IN_PACKAGE,
    SF_AND,
    SF_OR,
    SF_WHEN,
    SF_UNLESS,
    SF_COND,
    SF_CASE,
    SF_ECASE,
    SF_DOLIST,
    SF_DOTIMES,
    SF_DESTRUCTURING_BIND,
    SF_IGNORE_ERRORS,
    SF_HANDLER_CASE,
    SF_UNWIND_PROTECT,
    SF_SETF,
    SF_PUSH,
    SF_PUSHNEW,
    SF_POP,
    SF_INCF,
    SF_DECF,
    SF_ROTATEF,
    SF_LOOP,
    SF_DEFINE_EXTENSION,
    SF_QUASIQUOTE,
    SF_EVAL,
    SF_PROG1,
    SF_CHECK_TYPE,
    SF_MULTIPLE_VALUE_LIST
};

enum lisp_ctl_kind {
    CTL_TOP = 1,
    CTL_CATCH,
    CTL_BLOCK,
    CTL_CLEANUP,
    CTL_DYNBIND
};

#define LISP_MAX_SYMBOLS 32768u
#define LISP_MAX_PACKAGES 64u
#define LISP_NAME_POOL (1u << 20)
#define LISP_MAX_BLOCKS 1024u
#define LISP_BLOCK_SIZE (1u << 20)
#define LISP_MAX_REGIONS 256u
#define LISP_RESERVE_BYTES ((size_t)LISP_MAX_BLOCKS * LISP_BLOCK_SIZE)
#define LISP_MAX_CTL 4096
#define LISP_MAX_MV 16
#define LISP_MAX_DEPTH 512

struct lisp_obj {
    uint8_t type;
    uint8_t flags;
    uint16_t aux;
    uint32_t size;
};

struct lisp_symbol {
    struct lisp_obj h;
    uint8_t package;
    uint8_t special_id;
    uint16_t name_len;
    uint32_t hash;
    char *name;
    lisp_value value;
    lisp_value function;
};

struct lisp_cons {
    struct lisp_obj h;
    lisp_value car;
    lisp_value cdr;
};

struct lisp_int {
    struct lisp_obj h;
    int64_t value;
};

struct lisp_ratio {
    struct lisp_obj h;
    int64_t num;
    int64_t den;
};

struct lisp_double {
    struct lisp_obj h;
    double value;
};

struct lisp_string {
    struct lisp_obj h;
    uint32_t len;
    uint32_t byte_len;
    char data[];
};

enum lisp_fn_info {
    FNI_KNOWN = 1u << 0,
    FNI_ARMED = 1u << 2,
    FNI_COMPILED = 1u << 4
};

struct lisp_code;

struct lisp_function {
    struct lisp_obj h;
    uint8_t kind;
    uint8_t info;
    int16_t min_args;
    int16_t max_args;
    lisp_primitive fn;
    uint32_t name_len;
    const char *name;
    lisp_value self_name;
    lisp_value params;
    lisp_value body;
    struct lisp_region *gen;
    const struct lisp_code *code;
    uint32_t upval_count;
    lisp_value *upvals;
};

struct lisp_hashtable {
    struct lisp_obj h;
    uint32_t count;
    lisp_value test;
    lisp_value entries;
};

struct lisp_condition {
    struct lisp_obj h;
    lisp_value class;
    lisp_value message;
};

struct lisp_package {
    bool used;
    char name[48];
    char nickname[48];
    uint32_t export_count;
    lisp_value symbols;
};

struct lisp_region;

struct lisp_block {
    uint32_t used;
    uint32_t next;
    uint8_t in_use;
    uint8_t kind;
    uint8_t mapped;
    uint8_t pad;
    struct lisp_region *owner;
};

struct lisp_region {
    int kind;
    bool in_use;
    bool dropped;
    uint32_t pin_count;
    uint32_t first;
    uint32_t last;
    uint64_t used;
    uint64_t high_water;
    char name[64];
    uint32_t package;
    struct lisp_region *next;
};

struct lisp_ctl {
    uint8_t kind;
    bool armed;
    uint32_t vm_sp;
    uint32_t vm_fp;
    jmp_buf jb;
    lisp_value name;
    lisp_value form;
    struct lisp_symbol *sym;
    lisp_value old;
};

struct lisp_runtime {
    uint64_t arena_peak;
    uint32_t memo_epochs;
    struct lisp_symbol *symbols;
    uint32_t symbol_count;
    uint32_t *intern_table;
    uint32_t intern_cap;
    uint32_t intern_count;
    char *name_pool;
    size_t name_used;
    struct lisp_package *packages;
    struct lisp_block *blocks;
    uint64_t region_limit;
    uint64_t heap_used;
    struct lisp_region *regions;
    struct lisp_region arena;
    struct lisp_region system;
    struct lisp_region *cur_region;
    struct lisp_region *generations;
    uint64_t persistent_used;
    bool persistent_dirty;
    uint64_t persistent_high_water;
    uint64_t reclaim_count;
    uint64_t reclaim_longest_us;
    uint64_t steps;
    uint64_t steps_limit;
    uint64_t steps_total_last;
    uint64_t deadline_at;
    uint32_t watched_depth;
    uint64_t held_clock_ns;
    uint64_t turn_clock_ns;
    uint64_t pending_steps;
    uint64_t pending_deadline_ns;
    uint64_t budget_failures;
    int call_depth;
    int limited_depth;
    int load_depth;
    uint32_t cur_package;
    struct lisp_ctl *ctl;
    int ctl_top;
    lisp_value mv[LISP_MAX_MV];
    int mv_count;
    uint64_t rng_state;
    bool initialised;
    void *cache_reservation;
    lisp_value oom_condition;
    const char *current_hook;

    struct lisp_symbol *sym_nil;
    struct lisp_symbol *sym_t;
    struct lisp_symbol *sym_unbound;
    struct lisp_symbol *sym_quote;
    struct lisp_symbol *sym_function;
    struct lisp_symbol *sym_quasiquote;
    struct lisp_symbol *sym_unquote;
    struct lisp_symbol *sym_unquote_splicing;
    struct lisp_symbol *sym_rest;
    struct lisp_symbol *sym_optional;
    struct lisp_symbol *sym_key;
    struct lisp_symbol *sym_allow_other_keys;
    struct lisp_symbol *sym_aux;
    struct lisp_symbol *sym_body;
    struct lisp_symbol *sym_whole;
    struct lisp_symbol *sym_environment;
    struct lisp_symbol *sym_otherwise;
    struct lisp_symbol *sym_error;
    struct lisp_symbol *sym_keyword_test;
    struct lisp_symbol *sym_keyword_key;
    struct lisp_symbol *sym_keyword_initial_element;
    struct lisp_symbol *sym_keyword_start;
    struct lisp_symbol *sym_keyword_end;
    struct lisp_symbol *sym_keyword_from_end;
    struct lisp_symbol *sym_keyword_radix;
    struct lisp_symbol *sym_keyword_junk_allowed;
    struct lisp_symbol *sym_keyword_start2;
    struct lisp_symbol *sym_keyword_end2;
    struct lisp_symbol *sym_keyword_initial_value;
    struct lisp_symbol *sym_keyword_test_not;
    uint32_t builtin_redefined;
};

extern struct lisp_runtime lisp;

#define LISP_FIXNUM_MIN (-(int64_t)(UINT64_C(1) << 62))
#define LISP_FIXNUM_MAX (((int64_t)1 << 62) - 1)
#define MAKE_FIXNUM(x) ((((lisp_value)(uint64_t)(x)) << 1) | (lisp_value)1u)
#define MAKE_CHAR(cp) ((((lisp_value)(uint32_t)(cp)) << 2) | (lisp_value)2u)

static inline bool is_fixnum(lisp_value v) { return (v & 1u) != 0; }
static inline bool is_imm_char(lisp_value v) { return (v & 3u) == 2u; }
static inline bool is_heap_ptr(lisp_value v) { return (v & 3u) == 0u; }
static inline bool is_obj(lisp_value v) { return (v & 7u) == 0u; }
static inline int64_t FIXVAL(lisp_value v) { return (int64_t)v >> 1; }
static inline uint32_t CHARVAL(lisp_value v) { return (uint32_t)(v >> 2); }

#define OBJ(v) ((struct lisp_obj *)(uintptr_t)(v))
#define PTR(v, t) ((struct t *)(uintptr_t)(v))
#define VAL(p) ((lisp_value)(uintptr_t)(p))
#define CONS_TAG 4u
#define CONS_PTR(v) ((struct lisp_cons *)((uintptr_t)(v) - CONS_TAG))
#define CONS_VAL(p) ((lisp_value)(uintptr_t)(p) + CONS_TAG)

static inline uint8_t value_type(lisp_value v)
{
    if (v & 1u) return LT_INT;
    if (v & 2u) return LT_CHAR;
    if (v & 4u) return LT_CONS;
    return OBJ(v)->type;
}
#define TYPE(v) value_type(v)

#define NIL_VAL VAL(lisp.sym_nil)
#define T_VAL VAL(lisp.sym_t)

#define CAR(v) (CONS_PTR(v)->car)
#define CDR(v) (CONS_PTR(v)->cdr)

#define LIST1(a) lisp_cons((a), NIL_VAL)
#define LIST2(a, b) lisp_cons((a), lisp_cons((b), NIL_VAL))
#define LIST3(a, b, c) lisp_cons((a), lisp_cons((b), lisp_cons((c), NIL_VAL)))
#define LIST4(a, b, c, d) lisp_cons((a), lisp_cons((b), lisp_cons((c), lisp_cons((d), NIL_VAL))))

static inline bool obj_is(lisp_value v, uint8_t t) { return is_obj(v) && OBJ(v)->type == t; }
static inline bool nilp(lisp_value v) { return v == NIL_VAL; }
static inline bool consp(lisp_value v) { return (v & 7u) == CONS_TAG; }
static inline bool symbolp(lisp_value v) { return obj_is(v, LT_SYMBOL); }
static inline bool intp(lisp_value v) { return is_fixnum(v) || obj_is(v, LT_INT); }
static inline bool doublep(lisp_value v) { return obj_is(v, LT_DOUBLE); }
static inline bool ratiop(lisp_value v) { return obj_is(v, LT_RATIO); }
static inline bool numberp(lisp_value v) {
    if (is_fixnum(v)) return true;
    if (!is_obj(v)) return false;
    uint8_t t = OBJ(v)->type;
    return t == LT_INT || t == LT_RATIO || t == LT_DOUBLE;
}
static inline bool stringp(lisp_value v) { return obj_is(v, LT_STRING); }
static inline bool charp(lisp_value v) { return is_imm_char(v); }
static inline bool functionp(lisp_value v) { return obj_is(v, LT_FUNCTION); }
static inline struct lisp_symbol *SYM(lisp_value v) { return PTR(v, lisp_symbol); }
static inline int64_t INTVAL(lisp_value v) { return is_fixnum(v) ? FIXVAL(v) : PTR(v, lisp_int)->value; }
static inline double DBLVAL(lisp_value v) { return PTR(v, lisp_double)->value; }
static inline bool truthy(lisp_value v) { return v != NIL_VAL; }
static inline lisp_value truth(bool b) { return b ? T_VAL : NIL_VAL; }
static inline void mv_return1(lisp_value v)
{
    lisp.mv[0] = v;
    lisp.mv_count = 1;
}

void check_steps_slow(void);

static inline void check_steps(void)
{
    lisp.steps++;
    if ((lisp.steps_limit && lisp.steps > lisp.steps_limit) || (lisp.steps & 1023u) == 0)
        check_steps_slow();
}

struct lisp_buf {
    char *data;
    size_t len;
    size_t cap;
    bool owned;
};

void buf_init(struct lisp_buf *buf, char *data, size_t cap);
bool buf_init_growable(struct lisp_buf *buf, size_t cap);
void buf_putc(struct lisp_buf *buf, char c);
void buf_puts(struct lisp_buf *buf, const char *s);
void buf_putn(struct lisp_buf *buf, const char *s, size_t n);
void buf_printf(struct lisp_buf *buf, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

void *heap_alloc_in(struct lisp_region *region, size_t bytes);
void *heap_alloc(size_t bytes);
struct lisp_region *heap_current_region(void);
void region_reset(struct lisp_region *region);
void region_destroy(struct lisp_region *region);
struct lisp_region *region_new(int kind, const char *name, uint32_t package);
struct lisp_region *persistent_begin(void);
void persistent_end(struct lisp_region *region);
lisp_value heap_deep_copy(lisp_value value, struct lisp_region *dst);
lisp_value heap_copy_into(lisp_value value, struct lisp_region *dst);
bool heap_appendable(struct lisp_region *region);
struct lisp_region *heap_region_of(const void *ptr);
lisp_value heap_store(const void *container, lisp_value value);
void heap_arena_reset(void);
void heap_reclaim_dropped(void);
void heap_reset_blocks(void);
void heap_set_reservation(void *base);
void heap_shutdown(void);
_Noreturn void lisp_oom(void);
lisp_value lisp_keep(lisp_value value);
void lisp_release(lisp_value value);
lisp_value *lisp_upvals_alloc(struct lisp_region *region, uint32_t count);
uint64_t lisp_now_ns(void);
uint64_t lisp_cpu_ns(void);

struct lisp_symbol *symbol_intern(uint32_t package, const char *name, size_t len, bool uninterned);
struct lisp_symbol *symbol_find(uint32_t package, const char *name, size_t len);
struct lisp_symbol *symbol_intern_c(uint32_t package, const char *name);
lisp_value lisp_intern_token(uint32_t package, const char *name, size_t len, bool keyword, bool uninterned);
bool symbol_is_keyword(lisp_value v);
uint32_t package_find(const char *name);
uint32_t package_find_or_create(const char *name);
void package_drop(uint32_t package);
void symbol_make_special(struct lisp_symbol *sym);
void symbol_defun(struct lisp_symbol *sym, lisp_value fn);
void lisp_register_builtin(const char *name, lisp_primitive fn, int min_args, int max_args);
void lisp_register_internal(const char *name, lisp_primitive fn, int min_args, int max_args);
void lisp_register_special(const char *name, int id);
void lisp_set_current_package(uint32_t pkg);

lisp_value make_closure(lisp_value params, lisp_value body, lisp_value name);
lisp_value make_builtin(lisp_primitive fn, const char *name, int min_args, int max_args);
lisp_value apply_function(lisp_value fn, int argc, lisp_value *argv);
lisp_value apply_closure(struct lisp_function *fn, int argc, lisp_value *argv);

static inline lisp_value apply_fast(lisp_value fn, int argc, lisp_value *argv)
{
    if (TYPE(fn) == LT_FUNCTION) {
        struct lisp_function *f = PTR(fn, lisp_function);
        if (f->kind == FN_CLOSURE) {
            check_steps();
            return apply_closure(f, argc, argv);
        }
        if (argc >= f->min_args && (f->max_args < 0 || argc <= f->max_args)) {
            check_steps();
            lisp.mv_count = 0;
            lisp_value result = f->fn(argc, argv);
            if (lisp.mv_count == 0 || lisp.mv[0] != result)
                mv_return1(result);
            return lisp.mv[0];
        }
    }
    return apply_function(fn, argc, argv);
}
void lisp_compile_closure(struct lisp_function *fn);
void lisp_compile_cleanup(int target_ctl);
lisp_value lisp_vm_apply(struct lisp_function *fn, int argc, lisp_value *argv);
lisp_value lisp_vm_call1(lisp_value fn, lisp_value arg);
lisp_value lisp_vm_call2(lisp_value fn, lisp_value a, lisp_value b);
bool lisp_code_fast_apply1(const struct lisp_code *code, lisp_value arg, lisp_value *out);
uint32_t lisp_vm_sp_get(void);
void lisp_vm_sp_set(uint32_t sp);
uint32_t lisp_vm_fp_get(void);
void lisp_vm_fp_set(uint32_t fp);
lisp_value lisp_vm_current_name(void);
void lisp_vm_init(void);
void lisp_vm_reset(void);
void lisp_vm_shutdown(void);
lisp_value lisp_eval_compiled(lisp_value form);
lisp_value eval_defun_form(lisp_value name, lisp_value fn, bool is_macro);
lisp_value eval_defvar_form(lisp_value name, lisp_value val, bool force);
lisp_value eval_in_package(lisp_value target);
lisp_value eval_define_extension_call(lisp_value name, lisp_value reads, lisp_value state, lisp_value fn, lisp_value admission);
static inline void lisp_mark_builtin_redefined(struct lisp_symbol *sym) {
    if (sym && TYPE(sym->function) == LT_FUNCTION && PTR(sym->function, lisp_function)->kind == FN_BUILTIN)
        lisp.builtin_redefined++;
}
lisp_value variable_value(lisp_value sym);
void set_variable(lisp_value sym, lisp_value value);
void restore_dynamic_to(int ctl_index);
lisp_value eval_unwind_thunk(lisp_value body_fn, lisp_value cleanup_fn);
lisp_value eval_ignore_errors_thunk(lisp_value body_fn);
lisp_value eval_handler_case_thunk(lisp_value body_fn, lisp_value handler_fn);
lisp_value eval_block_thunk(lisp_value name, lisp_value body_fn);

bool lisp_type_check(lisp_value value, lisp_value type);
bool case_match(lisp_value key, lisp_value spec);
lisp_value eval(lisp_value form);
_Noreturn void throw_error_value(lisp_value condition);
_Noreturn void throw_return(lisp_value name, int count, lisp_value *values);
lisp_value make_condition(const char *message);
lisp_value condition_message(lisp_value condition);
int push_ctl(int kind);
void pop_ctl(int index);
_Noreturn void unwind_to(int index);
const char *lisp_error_message(void);
void lisp_set_limits(uint64_t steps, uint64_t deadline_ns);
void lisp_end_turn(void);
int lisp_init(size_t region_bytes);
int lisp_escape_count(void);
lisp_value lisp_escape_condition(void);
const lisp_value *lisp_escape_values_ptr(void);
void lisp_signal_error(const char *msg);
void lisp_set_error_location(const char *file, int line);
void lisp_clear_location(void);
bool lisp_loading(void);
lisp_value lisp_analyse_and_eval(lisp_value form);
void lisp_analyse_form(lisp_value form, lisp_value file_functions, lisp_value file_variables);

struct kw {
    bool has_test, has_test_not, has_key, has_start, has_end, has_from_end, has_radix, has_junk;
    bool has_start2, has_end2, has_initial_value, has_initial_element, has_count;
    lisp_value test, key, start, end, start2, end2, initial_value, initial_element, count;
    lisp_value from_end, radix, test_not;
    bool junk;
};

void kw_parse(int argc, lisp_value *argv, int base, struct kw *kw);
lisp_value lisp_kw_key(struct kw *kw, lisp_value v);
bool lisp_kw_test(struct kw *kw, lisp_value a, lisp_value b);

struct lisp_actx {
    lisp_value vars[512];
    int var_top;
    lisp_value funcs[512];
    int func_top;
    lisp_value file_funcs;
    lisp_value file_vars;
};

void actx_init(struct lisp_actx *ctx, lisp_value file_funcs, lisp_value file_vars);
void analyse_expr(struct lisp_actx *ctx, lisp_value form);
void analyse_push_var(struct lisp_actx *ctx, lisp_value sym);
void analyse_push_pattern(struct lisp_actx *ctx, lisp_value pattern);
void analyse_push_func(struct lisp_actx *ctx, lisp_value sym);
enum loop_for_kind { LF_IN, LF_ON, LF_ACROSS, LF_FROM, LF_EQ };
enum loop_bound_kind { LB_NONE, LB_TO, LB_BELOW, LB_DOWNTO };
enum loop_acc_kind { ACC_COLLECT, ACC_APPEND, ACC_NCONC, ACC_SUM, ACC_COUNT, ACC_MAX, ACC_MIN };
enum loop_act_kind {
    ACT_COLLECT,
    ACT_APPEND,
    ACT_NCONC,
    ACT_SUM,
    ACT_COUNT,
    ACT_MAX,
    ACT_MIN,
    ACT_DO,
    ACT_RETURN,
    ACT_THEREIS,
    ACT_ALWAYS
};

struct loop_for {
    int kind;
    lisp_value pattern;
    lisp_value expr;
    lisp_value then_expr;
    lisp_value by;
    lisp_value from_expr;
    lisp_value bound;
    int bound_kind;
    lisp_value state;
    lisp_value step_fn;
    int64_t index;
};

struct loop_acc {
    int kind;
    lisp_value var;
    lisp_value value;
    lisp_value tail;
    bool anonymous;
    bool used;
    int slot;
};

struct loop_act {
    int kind;
    lisp_value guard;
    bool negate;
    lisp_value expr;
    lisp_value forms;
    int acc;
};

struct loop_plan {
    struct loop_for fors[16];
    struct loop_acc accs[16];
    struct loop_act acts[64];
    lisp_value with_vars[32];
    lisp_value with_inits[32];
    lisp_value finally_forms[32];
    int nf, na, nb, nw, nfin;
    lisp_value while_expr;
    lisp_value repeat_expr;
    bool while_after_for;
    bool always_used;
};

bool loop_parse(lisp_value clauses, struct loop_plan *plan, bool error_on_fail);
void loop_analyse(struct lisp_actx *ctx, lisp_value clauses);

struct lisp_reader {
    const char *text;
    size_t len;
    size_t pos;
    int line;
    const char *file;
    uint32_t package;
    bool allow_backquote;
    int depth;
};

void reader_init(struct lisp_reader *rd, const char *file, const char *text, size_t len, uint32_t package, bool allow_backquote);
bool reader_done(struct lisp_reader *rd);
lisp_value reader_next(struct lisp_reader *rd, bool data_mode, int *line_out);
void reader_error(struct lisp_reader *rd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

size_t print_value(lisp_value value, bool readably, struct lisp_buf *buf);
lisp_value lisp_format(const char *control, size_t len, int argc, lisp_value *argv);
void print_double(struct lisp_buf *buf, double value);
void print_integer(struct lisp_buf *buf, int64_t value);

lisp_value cons(lisp_value car, lisp_value cdr);
static inline void cons_append(lisp_value *head, lisp_value *tail, lisp_value value)
{
    lisp_value cell = cons(value, NIL_VAL);
    if (nilp(*head))
        *head = cell;
    else
        CDR(*tail) = cell;
    *tail = cell;
}
lisp_value make_int_boxed(int64_t v);
static inline lisp_value make_int(int64_t v)
{
    if (v >= LISP_FIXNUM_MIN && v <= LISP_FIXNUM_MAX)
        return MAKE_FIXNUM(v);
    return make_int_boxed(v);
}
lisp_value make_ratio(int64_t num, int64_t den);
lisp_value make_double(double v);
static inline lisp_value make_char(uint32_t cp) { return MAKE_CHAR(cp); }
lisp_value make_string_len(const char *data, size_t len);
lisp_value make_string_raw(const char *data, size_t bytes, uint32_t cp_len);
lisp_value make_hashtable(lisp_value test);
lisp_value make_condition_obj(const char *message);
bool equal_value(lisp_value a, lisp_value b);
bool hash_table_match(lisp_value table, lisp_value a, lisp_value b);
bool eql_value(lisp_value a, lisp_value b);
int64_t require_int(lisp_value v, const char *what);
lisp_value require_number(lisp_value v, const char *what);
const char *require_string(lisp_value v, size_t *len, const char *what);
uint32_t require_char(lisp_value v, const char *what);
lisp_value bool_value(bool b);
lisp_value list_from_array(int n, lisp_value *items);
int list_length(lisp_value list);
lisp_value list_reverse_copy(lisp_value list);
lisp_value list_copy_shallow(lisp_value list);
lisp_value list_append2(lisp_value a, lisp_value b);
lisp_value list_nth(lisp_value list, int64_t n);
lisp_value list_nthcdr(lisp_value list, int64_t n);
lisp_value list_last(lisp_value list);
int64_t list_count(lisp_value list);
void mv_return2(lisp_value a, lisp_value b);
lisp_value number_add(lisp_value a, lisp_value b);
lisp_value number_sub(lisp_value a, lisp_value b);
lisp_value number_mul(lisp_value a, lisp_value b);
lisp_value number_div(lisp_value a, lisp_value b);
int number_compare(lisp_value a, lisp_value b, bool *ok);
double number_to_double(lisp_value v);
bool number_finite(lisp_value v);
void number_print(struct lisp_buf *buf, lisp_value v, bool readably);
uint32_t utf8_decode(const char *s, size_t len, size_t *advance);
size_t utf8_encode(uint32_t cp, char *out);
uint32_t utf8_strlen(const char *s, size_t len);
uint32_t string_char_at(lisp_value str, uint32_t index);
lisp_value string_from_range(lisp_value str, uint32_t start, uint32_t end);
lisp_value string_concat(int count, lisp_value *items);
#define LISP_PRIMITIVES(B, I, S, H) \
    B("CAR", car, 1, 1) B("CDR", cdr, 1, 1) B("CDDR", cddr, 1, 1) B("CAAR", caar, 1, 1) B("CDAR", cdar, 1, 1) \
    B("SIXTH", sixth, 1, 1) B("FIRST", first, 1, 1) B("SECOND", second, 1, 1) B("THIRD", third, 1, 1) \
    B("FOURTH", fourth, 1, 1) B("FIFTH", fifth, 1, 1) B("REST", rest, 1, 1) B("NTH", nth, 2, 2) \
    B("NTHCDR", nthcdr, 2, 2) B("LAST", last, 1, 2) B("LIST", list, 0, -1) B("LIST*", list_star, 0, -1) \
    B("CONS", cons, 2, 2) B("ACONS", acons, 3, 3) B("APPEND", append, 0, -1) B("COPY-LIST", copy_list, 1, 1) \
    B("COPY-SEQ", copy_seq, 1, 1) B("REVERSE", reverse, 1, 1) B("NREVERSE", nreverse, 1, 1) \
    B("LENGTH", length, 1, 1) B("MAKE-LIST", make_list, 1, -1) B("GETF", getf, 2, 3) B("MEMBER", member, 2, -1) \
    B("ASSOC", assoc, 2, -1) B("MAPCAR", mapcar, 2, -1) B("MAPC", mapc, 2, -1) B("MAPCAN", mapcan, 2, -1) \
    B("APPLY", apply, 2, -1) B("FUNCALL", funcall, 1, -1) B("REDUCE", reduce, 2, -1) B("REMOVE", remove, 2, -1) \
    B("REMOVE-IF", remove_if, 2, -1) B("REMOVE-IF-NOT", remove_if_not, 2, -1) B("DELETE", delete, 2, -1) \
    B("DELETE-IF", delete_if, 2, -1) B("REMOVE-DUPLICATES", remove_duplicates, 1, -1) B("FIND", find, 2, -1) \
    B("FIND-IF", find_if, 2, -1) B("POSITION", position, 2, -1) B("POSITION-IF", position_if, 2, -1) \
    B("SOME", some, 2, -1) B("EVERY", every, 2, -1) B("NOTANY", notany, 2, -1) B("COUNT-IF", count_if, 2, -1) \
    B("SET-DIFFERENCE", set_difference, 2, -1) B("INTERSECTION", intersection, 2, -1) B("UNION", union, 2, -1) \
    B("SUBSETP", subsetp, 2, -1) B("ADJOIN", adjoin, 2, -1) B("NCONC", nconc, 0, -1) \
    B("COPY-TREE", copy_tree, 1, 1) B("SORT", sort, 2, -1) B("STABLE-SORT", stable_sort, 2, -1) \
    B("SUBSEQ", subseq, 2, 3) B("SUBSTITUTE", substitute, 3, -1) B("SEARCH", search, 2, -1) B("MAP", map, 3, 3) \
    B("NULL", null, 1, 1) B("NOT", not, 1, 1) B("LISTP", listp, 1, 1) B("CONSP", consp, 1, 1) \
    B("STRINGP", stringp, 1, 1) B("INTEGERP", integerp, 1, 1) B("REALP", realp, 1, 1) B("ZEROP", zerop, 1, 1) \
    B("PLUSP", plusp, 1, 1) B("MINUSP", minusp, 1, 1) B("EVENP", evenp, 1, 1) B("ODDP", oddp, 1, 1) \
    B("DIGIT-CHAR-P", digit_char_p, 1, 2) B("KEYWORDP", keywordp, 1, 1) B("SYMBOLP", symbolp, 1, 1) \
    B("FUNCTIONP", functionp, 1, 1) B("NUMBERP", numberp, 1, 1) B("FLOATP", floatp, 1, 1) \
    B("RATIONALP", rationalp, 1, 1) B("CHARACTERP", characterp, 1, 1) B("VECTORP", vectorp, 1, 1) \
    B("FBOUNDP", fboundp, 1, 1) B("BOUNDP", boundp, 1, 1) B("SYMBOL-VALUE", symbol_value, 1, 1) \
    B("SYMBOL-FUNCTION", symbol_function, 1, 1) B("TYPEP", typep, 2, 2) B("+", add, 0, -1) B("-", sub, 1, -1) \
    B("*", mul, 0, -1) B("/", div, 1, -1) B("1+", one_plus, 1, 1) B("1-", one_minus, 1, 1) B("=", num_eq, 1, -1) \
    B("/=", num_ne, 1, -1) B("<", lt, 1, -1) B(">", gt, 1, -1) B("<=", le, 1, -1) B(">=", ge, 1, -1) \
    B("MIN", min, 1, -1) B("MAX", max, 1, -1) B("ABS", abs, 1, 1) B("MOD", mod, 2, 2) B("FLOOR", floor, 1, 2) \
    B("CEILING", ceiling, 1, 2) B("ROUND", round, 1, 2) B("TRUNCATE", truncate, 1, 2) B("FLOAT", float, 1, 2) \
    B("COERCE", coerce, 2, 2) B("SQRT", sqrt, 1, 1) I("%SPRING", spring, 6, 6) B("SIN", sin, 1, 1) \
    B("COS", cos, 1, 1) B("TANH", tanh, 1, 1) B("COSH", cosh, 1, 1) B("ACOSH", acosh, 1, 1) \
    B("EXPT", expt, 2, 2) B("LOGTEST", logtest, 2, 2) B("LDB", ldb, 2, 2) B("BYTE", byte, 2, 2) \
    B("LOGAND", logand, 0, -1) B("LOGANDC2", logandc2, 2, 2) B("LOGXOR", logxor, 0, -1) \
    B("LOGNOT", lognot, 1, 1) B("LOGIOR", logior, 0, -1) B("ASH", ash, 2, 2) B("SIGNUM", signum, 1, 1) \
    B("RANDOM", random, 1, 1) B("GET-INTERNAL-REAL-TIME", get_internal_time, 0, 0) \
    B("%FINITE-P", finite_p, 1, 1) B("CHAR", char, 2, 2) B("CHAR=", char_eq, 2, -1) B("CHAR<", char_lt, 2, -1) \
    B("CHAR-CODE", char_code, 1, 1) B("CODE-CHAR", code_char, 1, 1) B("ALPHA-CHAR-P", alpha_char_p, 1, 1) \
    B("ALPHANUMERICP", alphanumericp, 1, 1) B("CHAR-UPCASE", char_upcase, 1, 1) B("STRING", string_impl, 1, 1) \
    B("STRING=", string_eq, 2, -1) B("STRING-EQUAL", string_equal, 2, -1) B("STRING<", string_lt, 2, 2) \
    B("STRING>", string_gt, 2, 2) B("STRING<=", string_le, 2, 2) B("STRING-UPCASE", string_upcase, 1, 1) \
    B("STRING-DOWNCASE", string_downcase, 1, 1) B("STRING-TRIM", string_trim, 2, 2) \
    B("STRING-PREFIX-P", string_prefix_p, 2, 2) B("STRING-SUFFIX-P", string_suffix_p, 2, 2) \
    B("CONCATENATE", concatenate, 1, -1) B("MAKE-STRING", make_string, 1, -1) \
    B("PARSE-INTEGER", parse_integer, 1, -1) B("PARSE-NUMBER", parse_number, 1, 1) \
    B("READ-FROM-STRING", read_from_string, 1, -1) B("INTERN", intern, 1, 2) B("SYMBOL-NAME", symbol_name, 1, 1) \
    B("GENSYM", gensym, 0, 1) B("FORMAT", format, 2, -1) B("PRINC-TO-STRING", princ_to_string, 1, 1) \
    B("PRIN1-TO-STRING", prin1_to_string, 1, 1) B("WRITE-TO-STRING", write_to_string, 1, 1) B("EQ", eq, 2, 2) \
    B("EQL", eql, 2, 2) B("EQUAL", equal, 2, 2) B("VALUES", values, 0, -1) B("ERROR", error, 1, -1) \
    B("MAKE-HASH-TABLE", make_hash_table, 0, -1) B("GETHASH", gethash, 2, 3) B("REMHASH", remhash, 2, 2) \
    B("CLRHASH", clrhash, 1, 1) B("HASH-TABLE-COUNT", hash_count, 1, 1) B("MAPHASH", maphash, 2, 2) \
    I("%KEEP", keep, 1, 1) I("%R", runtime_read, 1, 1) I("%LIMIT", limit, 1, 1) \
    I("%COMMAND-NAME-P", command_name_p, 1, 1) I("%CHANGED-KEYS", changed_keys, 3, 3) \
    I("%EFFECTS-OF-KIND", effects_of_kind, 2, 2) I("%SAME-ELEMENTS-P", same_elements_p, 2, 2) \
    I("%CONSTRUCTION-HASH", construction_hash, 1, 1) I("%CONSTRUCTION-FIND", construction_find, 2, 2) \
    I("%CONSTRUCTION-COPY", construction_copy, 1, 1) B("COPY-DATA", copy_data, 1, 1) \
    I("%R!", runtime_write, 2, 2) I("%PERSIST-STATE", persist_state, 0, 0) B("CANONICAL-UI", canonical_ui, 1, 1) \
    B("UI", ui, 1, -1) I("%UI-LIST", ui_list, 3, 3) I("%UI-PROPERTIES", ui_properties, 2, 2) \
    I("%UI-LENGTH", ui_length, 1, 3) I("%UI-STRING", ui_string, 2, 3) I("%UI-KEY", ui_key, 1, 2) \
    I("%UI-EDGES", ui_edges, 1, 2) I("%UI-CHOICE", ui_choice, 2, 2) I("%UI-COLOR", ui_color, 1, 2) \
    I("%UI-DEFAULT", ui_default, 2, 2) I("%DOUBLE-FLOAT", double_float, 1, 1) \
    I("%FINITE-REAL-P", finite_real_p, 1, 1) I("%FINITE-FLOAT-P", finite_float_p, 1, 1) \
    H(lisp_runtime_symbols_init) H(lisp_ui_init) I("%RELEASE", release, 1, 1) \
    I("%CONDITION-MESSAGE", condition_message, 1, 1) I("%WITH-LIMITS", with_limits, 3, 3) \
    I("%BUDGET-FAILURES", budget_failures, 0, 0) I("%WITH-HELD-CLOCK", with_held_clock, 1, 1) \
    I("%LOAD-SOURCE", load_source, 3, 3) I("%DROP-PACKAGE", drop_package, 1, 1) I("%EXPORT", export, 1, 1) \
    I("%READ-SOURCE", read_source, 2, 2) I("%SYMBOL-DEFINITION", symbol_definition, 1, 1) \
    I("%SYMBOL-PACKAGE-NAME", symbol_package_name, 1, 1) \
    I("%SET-SYMBOL-DEFINITION", set_symbol_definition, 2, 2) I("%CATCH", catch, 2, 2) \
    I("%SYMBOL-VALUE", symbol_value_cell, 1, 1) I("%SET-SYMBOL-VALUE", set_symbol_value_cell, 2, 2) \
    I("%UNBIND-SYMBOL", unbind_symbol, 1, 1) S("QUOTE", SF_QUOTE) S("FUNCTION", SF_FUNCTION) S("IF", SF_IF) \
    S("PROGN", SF_PROGN) S("LET", SF_LET) S("LET*", SF_LET_STAR) S("SETQ", SF_SETQ) S("FLET", SF_FLET) \
    S("LABELS", SF_LABELS) S("LAMBDA", SF_LAMBDA) S("BLOCK", SF_BLOCK) S("RETURN-FROM", SF_RETURN_FROM) \
    S("RETURN", SF_RETURN) S("MULTIPLE-VALUE-BIND", SF_MULTIPLE_VALUE_BIND) \
    S("MULTIPLE-VALUE-SETQ", SF_MULTIPLE_VALUE_SETQ) S("DECLARE", SF_DECLARE) S("DECLAIM", SF_DECLAIM) \
    S("DEFUN", SF_DEFUN) S("DEFPARAMETER", SF_DEFPARAMETER) S("DEFVAR", SF_DEFVAR) S("DEFMACRO", SF_DEFMACRO) \
    S("IN-PACKAGE", SF_IN_PACKAGE) S("AND", SF_AND) S("OR", SF_OR) S("WHEN", SF_WHEN) S("UNLESS", SF_UNLESS) \
    S("COND", SF_COND) S("CASE", SF_CASE) S("ECASE", SF_ECASE) S("DOLIST", SF_DOLIST) S("DOTIMES", SF_DOTIMES) \
    S("DESTRUCTURING-BIND", SF_DESTRUCTURING_BIND) S("IGNORE-ERRORS", SF_IGNORE_ERRORS) \
    S("HANDLER-CASE", SF_HANDLER_CASE) S("UNWIND-PROTECT", SF_UNWIND_PROTECT) S("SETF", SF_SETF) \
    S("PUSH", SF_PUSH) S("PUSHNEW", SF_PUSHNEW) S("POP", SF_POP) S("INCF", SF_INCF) S("DECF", SF_DECF) \
    S("ROTATEF", SF_ROTATEF) S("LOOP", SF_LOOP) S("DEFINE-EXTENSION", SF_DEFINE_EXTENSION) S("EVAL", SF_EVAL) \
    S("QUASIQUOTE", SF_QUASIQUOTE) S("MULTIPLE-VALUE-LIST", SF_MULTIPLE_VALUE_LIST) S("PROG1", SF_PROG1) \
    S("CHECK-TYPE", SF_CHECK_TYPE) H(lisp_eval_symbols_init)
#define LISP_PROTO(n, f, a, b) lisp_value builtin_##f(int argc, lisp_value *argv);
#define LISP_SKIP(...)
LISP_PRIMITIVES(LISP_PROTO, LISP_PROTO, LISP_SKIP, LISP_SKIP)
lisp_value list_to_array(lisp_value list, int *count_out);
lisp_value keyword_get(lisp_value plist, lisp_value key, lisp_value deflt);
lisp_value builtin_string(lisp_value *argv, int argc);
_Noreturn void lisp_fail_format(const char *control, int argc, lisp_value *argv);
void lisp_runtime_symbols_init(void);
void lisp_eval_symbols_init(void);
void lisp_ui_init(void);
bool lisp_kw_direct_test(lisp_value fn, lisp_value a, lisp_value b, bool *result);

int init_symbols(void);
int init_primitives(void);

#endif
