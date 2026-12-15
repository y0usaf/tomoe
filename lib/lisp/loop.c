#include <string.h>
#include <stdio.h>

#include "lisp-internal.h"

static bool name_is(lisp_value v, const char *name)
{
    return symbolp(v) && strcmp(SYM(v)->name, name) == 0;
}

static bool clause_keyword(lisp_value v)
{
    static const char *names[] = {
        "FOR", "AS", "WITH", "REPEAT", "WHILE", "WHEN", "UNLESS", "COLLECT", "APPEND",
        "NCONC", "SUM", "COUNT", "MAXIMIZE", "MINIMIZE", "DO", "RETURN", "THEREIS",
        "FINALLY", "END", "IN", "ON", "FROM", "TO", "BELOW", "DOWNTO", "BY", "THEN", "INTO"
    };
    if (!symbolp(v))
        return false;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(SYM(v)->name, names[i]) == 0)
            return true;
    return false;
}

static int find_acc(struct loop_acc *accs, int na, lisp_value var)
{
    for (int i = 0; i < na; i++)
        if (accs[i].var == var)
            return i;
    return -1;
}


static bool loop_fail(bool error_on_fail, const char *message)
{
    if (!error_on_fail)
        return false;
    lisp_error("%s", message);
}

static bool loop_fail_tokens(bool error_on_fail, lisp_value *tokens, int start, int n,
        const char *problem, const char *subject)
{
    if (!error_on_fail)
        return false;
    char shown[600];
    size_t used = 0;
    shown[0] = '\0';
    for (int j = start; j < n && used < sizeof(shown) - 1; j++)
        used += (size_t)lisp_print(tokens[j], true, shown + used, sizeof(shown) - used);
    if (subject)
        lisp_error("%s %s in %s", problem, subject, shown);
    lisp_error("%s in %s", problem, shown);
}

static int acc_kind_of(const char *name)
{
    static const char *const names[] = {
        "COLLECT", "APPEND", "NCONC", "SUM", "COUNT", "MAXIMIZE", "MINIMIZE"
    };
    for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++)
        if (strcmp(name, names[i]) == 0)
            return i;
    return -1;
}

static struct loop_act *new_act(struct loop_plan *plan)
{
    if (plan->nb >= 64)
        return NULL;
    struct loop_act *act = &plan->acts[plan->nb++];
    memset(act, 0, sizeof(*act));
    act->guard = NIL_VAL;
    act->expr = NIL_VAL;
    act->forms = NIL_VAL;
    return act;
}

static lisp_value do_forms(lisp_value *tokens, int n, int *i)
{
    lisp_value forms = LIST1(tokens[(*i)++]);
    lisp_value tail = forms;
    while (*i < n && consp(tokens[*i]) && !clause_keyword(tokens[*i])) {
        CDR(tail) = LIST1(tokens[(*i)++]);
        tail = CDR(tail);
    }
    return forms;
}

static bool parse_acc_action(struct loop_plan *plan, lisp_value *tokens, int n, int *i,
        bool error_on_fail, int kind, struct loop_act *act)
{
    act->kind = kind;
    act->expr = tokens[(*i)++];
    lisp_value var = NIL_VAL;
    if (*i < n && name_is(tokens[*i], "INTO")) {
        (*i)++;
        if (*i >= n)
            return loop_fail(error_on_fail, "LOOP: missing INTO variable");
        var = tokens[(*i)++];
    }
    int found = var ? find_acc(plan->accs, plan->na, var) : -1;
    if (found < 0) {
        if (plan->na >= 16)
            return loop_fail(error_on_fail, "LOOP: too many accumulators");
        found = plan->na++;
        plan->accs[found].kind = (enum loop_acc_kind)kind;
        plan->accs[found].var = var;
        plan->accs[found].value = NIL_VAL;
        plan->accs[found].tail = NIL_VAL;
        plan->accs[found].anonymous = nilp(var);
        plan->accs[found].used = false;
        plan->accs[found].slot = -1;
    }
    act->acc = found;
    return true;
}


bool loop_parse(lisp_value clauses, struct loop_plan *plan, bool error_on_fail)
{
    memset(plan, 0, sizeof(*plan));
    plan->while_expr = NIL_VAL;
    plan->repeat_expr = NIL_VAL;
    lisp_value tokens[512];
    int n = 0;
    lisp_value p = clauses;
    while (consp(p) && n < 512) {
        tokens[n++] = CAR(p);
        p = CDR(p);
    }
    if (consp(p))
        return loop_fail(error_on_fail, "LOOP: too many clauses");
    int i = 0;
    while (i < n) {
        lisp_value token = tokens[i++];
        if (!symbolp(token)) {
            if (!consp(token)) {
                if (!error_on_fail)
                    return false;
                char shown[160];
                lisp_print(token, true, shown, sizeof(shown));
                lisp_error("LOOP: unsupported clause %s", shown);
            }
            struct loop_act *act = new_act(plan);
            if (!act)
                return loop_fail(error_on_fail, "LOOP: too many clauses");
            act->forms = LIST1(token);
            act->kind = ACT_DO;
            continue;
        }
        const char *name = SYM(token)->name;
        if (strcmp(name, "IF") == 0) {
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: IF needs a test");
            lisp_value guard = tokens[i];
            tokens[i - 1] = VAL(symbol_intern(PKG_TOMOE, "WHEN", 4, false));
            int else_at = -1;
            for (int j = i + 1; j < n; j++)
                if (symbolp(tokens[j]) && strcmp(SYM(tokens[j])->name, "ELSE") == 0) {
                    else_at = j;
                    break;
                }
            if (else_at >= 0) {
                if (n + 1 > 512)
                    return loop_fail(error_on_fail, "LOOP: too many clauses");
                for (int j = n - 1; j > else_at; j--)
                    tokens[j + 1] = tokens[j];
                n += 1;
                tokens[else_at] = VAL(symbol_intern(PKG_TOMOE, "UNLESS", 6, false));
                tokens[else_at + 1] = guard;
            }
            i--;
            continue;
        }
        if (strcmp(name, "FOR") == 0 || strcmp(name, "AS") == 0) {
            if (plan->nf >= 16)
                return loop_fail(error_on_fail, "LOOP: too many FOR clauses");
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: FOR needs a variable");
            struct loop_for *clause = &plan->fors[plan->nf];
            memset(clause, 0, sizeof(*clause));
            clause->pattern = tokens[i++];
            clause->state = NIL_VAL;
            clause->from_expr = NIL_VAL;
            clause->bound = NIL_VAL;
            clause->by = NIL_VAL;
            clause->then_expr = NIL_VAL;
            clause->expr = NIL_VAL;
            clause->step_fn = NIL_VAL;
            clause->index = 0;
            int kind = -1;
            if (i < n && name_is(tokens[i], "IN"))
                kind = LF_IN;
            else if (i < n && name_is(tokens[i], "ON"))
                kind = LF_ON;
            else if (i < n && name_is(tokens[i], "ACROSS"))
                kind = LF_ACROSS;
            else if (i < n && name_is(tokens[i], "="))
                kind = LF_EQ;
            else if (i < n && name_is(tokens[i], "FROM"))
                kind = LF_FROM;
            else if (i < n && (name_is(tokens[i], "BELOW") || name_is(tokens[i], "TO") ||
                               name_is(tokens[i], "DOWNTO")))
                kind = LF_FROM;
            else
                return loop_fail_tokens(error_on_fail, tokens, 0, n,
                    "LOOP: bad FOR clause", NULL);
            clause->kind = kind;
            if (kind == LF_IN || kind == LF_ON || kind == LF_ACROSS) {
                i++;
                if (i >= n)
                    return loop_fail(error_on_fail, "LOOP: missing list");
                clause->expr = tokens[i++];
            } else if (kind == LF_EQ) {
                i++;
                if (i >= n)
                    return loop_fail(error_on_fail, "LOOP: missing initial value");
                clause->expr = tokens[i++];
                if (i < n && name_is(tokens[i], "THEN")) {
                    i++;
                    if (i >= n)
                        return loop_fail(error_on_fail, "LOOP: missing THEN value");
                    clause->then_expr = tokens[i++];
                }
            } else {
                clause->from_expr = make_int(0);
                if (name_is(tokens[i], "FROM")) {
                    i++;
                    if (i >= n)
                        return loop_fail(error_on_fail, "LOOP: missing start");
                    clause->from_expr = tokens[i++];
                }
                if (i < n && (name_is(tokens[i], "TO") || name_is(tokens[i], "BELOW") ||
                              name_is(tokens[i], "DOWNTO"))) {
                    clause->bound_kind = name_is(tokens[i], "TO") ? LB_TO :
                        name_is(tokens[i], "BELOW") ? LB_BELOW : LB_DOWNTO;
                    i++;
                    if (i >= n)
                        return loop_fail(error_on_fail, "LOOP: missing bound");
                    clause->bound = tokens[i++];
                }
            }
            if (i < n && name_is(tokens[i], "BY")) {
                i++;
                if (i >= n)
                    return loop_fail(error_on_fail, "LOOP: missing BY value");
                clause->by = tokens[i++];
            }
            plan->nf++;
            continue;
        }
        if (strcmp(name, "WITH") == 0) {
            if (plan->nw >= 32)
                return loop_fail(error_on_fail, "LOOP: too many WITH clauses");
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: WITH needs a variable");
            plan->with_vars[plan->nw] = tokens[i++];
            plan->with_inits[plan->nw] = NIL_VAL;
            if (i < n && name_is(tokens[i], "=")) {
                i++;
                if (i >= n)
                    return loop_fail(error_on_fail, "LOOP: missing WITH value");
                plan->with_inits[plan->nw] = tokens[i++];
            }
            plan->nw++;
            continue;
        }
        if (strcmp(name, "REPEAT") == 0) {
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: REPEAT needs a count");
            plan->repeat_expr = tokens[i++];
            continue;
        }
        if (strcmp(name, "WHILE") == 0) {
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: WHILE needs a test");
            if (plan->nf > 0)
                plan->while_after_for = true;
            plan->while_expr = tokens[i++];
            continue;
        }
        if (strcmp(name, "WHEN") == 0 || strcmp(name, "UNLESS") == 0) {
            bool negate = strcmp(name, "UNLESS") == 0;
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: WHEN needs a test");
            lisp_value guard = tokens[i++];
            if (i >= n || !symbolp(tokens[i]))
                return loop_fail_tokens(error_on_fail, tokens, 0, n,
                    i >= n ? "LOOP: WHEN needs a clause" : "LOOP: WHEN needs a clause, saw",
                    i >= n ? NULL : "value");
            const char *subname = SYM(tokens[i++])->name;
            struct loop_act *act = new_act(plan);
            if (!act)
                return loop_fail(error_on_fail, "LOOP: too many clauses");
            act->guard = guard;
            act->negate = negate;
            int kind = acc_kind_of(subname);
            if (kind >= 0) {
                if (i >= n)
                    return loop_fail(error_on_fail, "LOOP: missing expression");
                if (!parse_acc_action(plan, tokens, n, &i, error_on_fail, kind, act))
                    return false;
            } else if (strcmp(subname, "DO") == 0 || strcmp(subname, "RETURN") == 0 ||
                       strcmp(subname, "THEREIS") == 0) {
                if (i >= n)
                    return loop_fail(error_on_fail, "LOOP: missing form");
                if (strcmp(subname, "DO") == 0) {
                    act->kind = ACT_DO;
                    act->forms = do_forms(tokens, n, &i);
                } else {
                    act->kind = strcmp(subname, "RETURN") == 0 ? ACT_RETURN : ACT_THEREIS;
                    act->expr = tokens[i++];
                }
            } else {
                if (error_on_fail)
                    lisp_error("LOOP: unsupported clause %s after WHEN", subname);
                return false;
            }
            continue;
        }
        int acc_kind = acc_kind_of(name);
        if (acc_kind >= 0) {
            if (plan->nb >= 64)
                return loop_fail(error_on_fail, "LOOP: too many clauses");
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: missing expression");
            struct loop_act *act = new_act(plan);
            if (!act || !parse_acc_action(plan, tokens, n, &i, error_on_fail, acc_kind, act))
                return false;
            continue;
        }
        if (strcmp(name, "DO") == 0) {
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: DO needs a form");
            struct loop_act *act = new_act(plan);
            if (!act)
                return loop_fail(error_on_fail, "LOOP: too many clauses");
            act->kind = ACT_DO;
            act->forms = do_forms(tokens, n, &i);
            continue;
        }
        if (strcmp(name, "RETURN") == 0 || strcmp(name, "THEREIS") == 0 ||
            strcmp(name, "ALWAYS") == 0) {
            if (i >= n)
                return loop_fail(error_on_fail, "LOOP: missing expression");
            struct loop_act *act = new_act(plan);
            if (!act)
                return loop_fail(error_on_fail, "LOOP: too many clauses");
            act->kind = strcmp(name, "RETURN") == 0 ? ACT_RETURN :
                        strcmp(name, "ALWAYS") == 0 ? ACT_ALWAYS : ACT_THEREIS;
            act->expr = tokens[i++];
            continue;
        }
        if (strcmp(name, "FINALLY") == 0) {
            while (i < n) {
                lisp_value form = tokens[i++];
                if (name_is(form, "END"))
                    continue;
                if (plan->nfin < 32)
                    plan->finally_forms[plan->nfin++] = form;
            }
            break;
        }
        if (strcmp(name, "END") == 0)
            continue;
        return loop_fail_tokens(error_on_fail, tokens, i - 1, n,
            "LOOP: unsupported clause", name);
    }
    for (int k = 0; k < plan->nb; k++)
        if (plan->acts[k].kind == ACT_ALWAYS)
            plan->always_used = true;
    return true;
}
