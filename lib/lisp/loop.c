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
    if (consp(p)) {
        if (error_on_fail)
            lisp_error("LOOP: too many clauses");
        return false;
    }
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
            if (plan->nb >= 64) {
                if (error_on_fail)
                    lisp_error("LOOP: too many clauses");
                return false;
            }
            struct loop_act *act = &plan->acts[plan->nb++];
            memset(act, 0, sizeof(*act));
            act->guard = NIL_VAL;
            act->expr = NIL_VAL;
            act->forms = LIST1(token);
            act->kind = ACT_DO;
            continue;
        }
        const char *name = SYM(token)->name;
        if (strcmp(name, "IF") == 0) {
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: IF needs a test");
                return false;
            }
            lisp_value guard = tokens[i];
            tokens[i - 1] = VAL(symbol_intern(PKG_TOMOE, "WHEN", 4, false));
            int else_at = -1;
            for (int j = i + 1; j < n; j++)
                if (symbolp(tokens[j]) && strcmp(SYM(tokens[j])->name, "ELSE") == 0) {
                    else_at = j;
                    break;
                }
            if (else_at >= 0) {
                if (n + 1 > 512) {
                    if (error_on_fail)
                        lisp_error("LOOP: too many clauses");
                    return false;
                }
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
            if (plan->nf >= 16) {
                if (error_on_fail)
                    lisp_error("LOOP: too many FOR clauses");
                return false;
            }
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: FOR needs a variable");
                return false;
            }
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
            else {
                if (!error_on_fail)
                    return false;
                char shown[600];
                size_t used = 0;
                shown[0] = '\0';
                for (int j = 0; j < n && used < sizeof(shown) - 1; j++)
                    used += (size_t)lisp_print(tokens[j], true, shown + used, sizeof(shown) - used);
                lisp_error("LOOP: bad FOR clause in %s", shown);
            }
            clause->kind = kind;
            if (kind == LF_IN || kind == LF_ON || kind == LF_ACROSS) {
                i++;
                if (i >= n) {
                    if (error_on_fail)
                        lisp_error("LOOP: missing list");
                    return false;
                }
                clause->expr = tokens[i++];
            } else if (kind == LF_EQ) {
                i++;
                if (i >= n) {
                    if (error_on_fail)
                        lisp_error("LOOP: missing initial value");
                    return false;
                }
                clause->expr = tokens[i++];
                if (i < n && name_is(tokens[i], "THEN")) {
                    i++;
                    if (i >= n) {
                        if (error_on_fail)
                            lisp_error("LOOP: missing THEN value");
                        return false;
                    }
                    clause->then_expr = tokens[i++];
                }
            } else {
                clause->from_expr = make_int(0);
                if (name_is(tokens[i], "FROM")) {
                    i++;
                    if (i >= n) {
                        if (error_on_fail)
                            lisp_error("LOOP: missing start");
                        return false;
                    }
                    clause->from_expr = tokens[i++];
                }
                if (i < n && name_is(tokens[i], "TO")) {
                    clause->bound_kind = LB_TO;
                    i++;
                    if (i >= n) {
                        if (error_on_fail)
                            lisp_error("LOOP: missing bound");
                        return false;
                    }
                    clause->bound = tokens[i++];
                } else if (i < n && name_is(tokens[i], "BELOW")) {
                    clause->bound_kind = LB_BELOW;
                    i++;
                    if (i >= n) {
                        if (error_on_fail)
                            lisp_error("LOOP: missing bound");
                        return false;
                    }
                    clause->bound = tokens[i++];
                } else if (i < n && name_is(tokens[i], "DOWNTO")) {
                    clause->bound_kind = LB_DOWNTO;
                    i++;
                    if (i >= n) {
                        if (error_on_fail)
                            lisp_error("LOOP: missing bound");
                        return false;
                    }
                    clause->bound = tokens[i++];
                }
            }
            if (i < n && name_is(tokens[i], "BY")) {
                i++;
                if (i >= n) {
                    if (error_on_fail)
                        lisp_error("LOOP: missing BY value");
                    return false;
                }
                clause->by = tokens[i++];
            }
            plan->nf++;
            continue;
        }
        if (strcmp(name, "WITH") == 0) {
            if (plan->nw >= 32) {
                if (error_on_fail)
                    lisp_error("LOOP: too many WITH clauses");
                return false;
            }
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: WITH needs a variable");
                return false;
            }
            plan->with_vars[plan->nw] = tokens[i++];
            plan->with_inits[plan->nw] = NIL_VAL;
            if (i < n && name_is(tokens[i], "=")) {
                i++;
                if (i >= n) {
                    if (error_on_fail)
                        lisp_error("LOOP: missing WITH value");
                    return false;
                }
                plan->with_inits[plan->nw] = tokens[i++];
            }
            plan->nw++;
            continue;
        }
        if (strcmp(name, "REPEAT") == 0) {
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: REPEAT needs a count");
                return false;
            }
            plan->repeat_expr = tokens[i++];
            continue;
        }
        if (strcmp(name, "WHILE") == 0) {
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: WHILE needs a test");
                return false;
            }
            if (plan->nf > 0)
                plan->while_after_for = true;
            plan->while_expr = tokens[i++];
            continue;
        }
        if (strcmp(name, "WHEN") == 0 || strcmp(name, "UNLESS") == 0) {
            bool negate = strcmp(name, "UNLESS") == 0;
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: WHEN needs a test");
                return false;
            }
            lisp_value guard = tokens[i++];
            if (i >= n) {
                if (!error_on_fail)
                    return false;
                char shown[600];
                size_t used = 0;
                shown[0] = '\0';
                for (int j = 0; j < n && used < sizeof(shown) - 1; j++)
                    used += (size_t)lisp_print(tokens[j], true, shown + used, sizeof(shown) - used);
                lisp_error("LOOP: WHEN needs a clause in %s", shown);
            }
            lisp_value sub = tokens[i++];
            if (!symbolp(sub)) {
                if (!error_on_fail)
                    return false;
                char shown[600];
                size_t used = 0;
                shown[0] = '\0';
                for (int j = 0; j < n && used < sizeof(shown) - 1; j++)
                    used += (size_t)lisp_print(tokens[j], true, shown + used, sizeof(shown) - used);
                lisp_error("LOOP: WHEN needs a clause, saw %s in %s", "value", shown);
            }
            const char *subname = SYM(sub)->name;
            if (plan->nb >= 64) {
                if (error_on_fail)
                    lisp_error("LOOP: too many clauses");
                return false;
            }
            struct loop_act *act = &plan->acts[plan->nb++];
            memset(act, 0, sizeof(*act));
            act->guard = guard;
            act->negate = negate;
            act->expr = NIL_VAL;
            act->forms = NIL_VAL;
            if (strcmp(subname, "COLLECT") == 0 || strcmp(subname, "APPEND") == 0 ||
                strcmp(subname, "NCONC") == 0 || strcmp(subname, "SUM") == 0 ||
                strcmp(subname, "COUNT") == 0 || strcmp(subname, "MAXIMIZE") == 0 ||
                strcmp(subname, "MINIMIZE") == 0) {
                if (i >= n) {
                    if (error_on_fail)
                        lisp_error("LOOP: missing expression");
                    return false;
                }
                act->expr = tokens[i++];
                int kind = ACC_COLLECT;
                int actkind = ACT_COLLECT;
                if (strcmp(subname, "APPEND") == 0) {
                    kind = ACC_APPEND;
                    actkind = ACT_APPEND;
                } else if (strcmp(subname, "NCONC") == 0) {
                    kind = ACC_NCONC;
                    actkind = ACT_NCONC;
                } else if (strcmp(subname, "SUM") == 0) {
                    kind = ACC_SUM;
                    actkind = ACT_SUM;
                } else if (strcmp(subname, "COUNT") == 0) {
                    kind = ACC_COUNT;
                    actkind = ACT_COUNT;
                } else if (strcmp(subname, "MAXIMIZE") == 0) {
                    kind = ACC_MAX;
                    actkind = ACT_MAX;
                } else if (strcmp(subname, "MINIMIZE") == 0) {
                    kind = ACC_MIN;
                    actkind = ACT_MIN;
                }
                act->kind = actkind;
                lisp_value var = NIL_VAL;
                if (i < n && name_is(tokens[i], "INTO")) {
                    i++;
                    if (i >= n) {
                        if (error_on_fail)
                            lisp_error("LOOP: missing INTO variable");
                        return false;
                    }
                    var = tokens[i++];
                }
                int found = var ? find_acc(plan->accs, plan->na, var) : -1;
                if (found < 0) {
                    if (plan->na >= 16) {
                        if (error_on_fail)
                            lisp_error("LOOP: too many accumulators");
                        return false;
                    }
                    found = plan->na++;
                    plan->accs[found].kind = kind;
                    plan->accs[found].var = var;
                    plan->accs[found].value = NIL_VAL;
                    plan->accs[found].tail = NIL_VAL;
                    plan->accs[found].anonymous = nilp(var);
                    plan->accs[found].used = false;
                    plan->accs[found].slot = -1;
                }
                act->acc = found;
            } else if (strcmp(subname, "DO") == 0 || strcmp(subname, "RETURN") == 0 ||
                       strcmp(subname, "THEREIS") == 0) {
                if (i >= n) {
                    if (error_on_fail)
                        lisp_error("LOOP: missing form");
                    return false;
                }
                lisp_value first = tokens[i++];
                if (strcmp(subname, "DO") == 0) {
                    act->kind = ACT_DO;
                    lisp_value forms = LIST1(first);
                    lisp_value tail = forms;
                    while (i < n && consp(tokens[i]) && !clause_keyword(tokens[i])) {
                        CDR(tail) = LIST1(tokens[i++]);
                        tail = CDR(tail);
                    }
                    act->forms = forms;
                } else {
                    act->kind = strcmp(subname, "RETURN") == 0 ? ACT_RETURN : ACT_THEREIS;
                    act->expr = first;
                }
            } else {
                if (error_on_fail)
                    lisp_error("LOOP: unsupported clause %s after WHEN", subname);
                return false;
            }
            continue;
        }
        if (strcmp(name, "COLLECT") == 0 || strcmp(name, "APPEND") == 0 ||
            strcmp(name, "NCONC") == 0 || strcmp(name, "SUM") == 0 ||
            strcmp(name, "COUNT") == 0 || strcmp(name, "MAXIMIZE") == 0 ||
            strcmp(name, "MINIMIZE") == 0) {
            if (plan->nb >= 64) {
                if (error_on_fail)
                    lisp_error("LOOP: too many clauses");
                return false;
            }
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: missing expression");
                return false;
            }
            struct loop_act *act = &plan->acts[plan->nb++];
            memset(act, 0, sizeof(*act));
            act->guard = NIL_VAL;
            act->expr = NIL_VAL;
            act->forms = NIL_VAL;
            int kind = ACC_COLLECT;
            int actkind = ACT_COLLECT;
            if (strcmp(name, "APPEND") == 0) {
                kind = ACC_APPEND;
                actkind = ACT_APPEND;
            } else if (strcmp(name, "NCONC") == 0) {
                kind = ACC_NCONC;
                actkind = ACT_NCONC;
            } else if (strcmp(name, "SUM") == 0) {
                kind = ACC_SUM;
                actkind = ACT_SUM;
            } else if (strcmp(name, "COUNT") == 0) {
                kind = ACC_COUNT;
                actkind = ACT_COUNT;
            } else if (strcmp(name, "MAXIMIZE") == 0) {
                kind = ACC_MAX;
                actkind = ACT_MAX;
            } else if (strcmp(name, "MINIMIZE") == 0) {
                kind = ACC_MIN;
                actkind = ACT_MIN;
            }
            act->kind = actkind;
            act->expr = tokens[i++];
            lisp_value var = NIL_VAL;
            if (i < n && name_is(tokens[i], "INTO")) {
                i++;
                if (i >= n) {
                    if (error_on_fail)
                        lisp_error("LOOP: missing INTO variable");
                    return false;
                }
                var = tokens[i++];
            }
            int found = var ? find_acc(plan->accs, plan->na, var) : -1;
            if (found < 0) {
                if (plan->na >= 16) {
                    if (error_on_fail)
                        lisp_error("LOOP: too many accumulators");
                    return false;
                }
                found = plan->na++;
                plan->accs[found].kind = kind;
                plan->accs[found].var = var;
                plan->accs[found].value = NIL_VAL;
                plan->accs[found].tail = NIL_VAL;
                plan->accs[found].anonymous = nilp(var);
                plan->accs[found].used = false;
                plan->accs[found].slot = -1;
            }
            act->acc = found;
            continue;
        }
        if (strcmp(name, "DO") == 0) {
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: DO needs a form");
                return false;
            }
            if (plan->nb >= 64) {
                if (error_on_fail)
                    lisp_error("LOOP: too many clauses");
                return false;
            }
            struct loop_act *act = &plan->acts[plan->nb++];
            memset(act, 0, sizeof(*act));
            act->guard = NIL_VAL;
            act->expr = NIL_VAL;
            act->forms = NIL_VAL;
            act->kind = ACT_DO;
            lisp_value forms = LIST1(tokens[i++]);
            lisp_value tail = forms;
            while (i < n && consp(tokens[i]) && !clause_keyword(tokens[i])) {
                CDR(tail) = LIST1(tokens[i++]);
                tail = CDR(tail);
            }
            act->forms = forms;
            continue;
        }
        if (strcmp(name, "RETURN") == 0 || strcmp(name, "THEREIS") == 0 ||
            strcmp(name, "ALWAYS") == 0) {
            if (i >= n) {
                if (error_on_fail)
                    lisp_error("LOOP: missing expression");
                return false;
            }
            if (plan->nb >= 64) {
                if (error_on_fail)
                    lisp_error("LOOP: too many clauses");
                return false;
            }
            struct loop_act *act = &plan->acts[plan->nb++];
            memset(act, 0, sizeof(*act));
            act->guard = NIL_VAL;
            act->expr = NIL_VAL;
            act->forms = NIL_VAL;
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
        if (!error_on_fail)
            return false;
        char shown[600];
        size_t used = 0;
        shown[0] = '\0';
        for (int j = i - 1; j < n && used < sizeof(shown) - 1; j++)
            used += (size_t)lisp_print(tokens[j], true, shown + used, sizeof(shown) - used);
        lisp_error("LOOP: unsupported clause %s in %s", name, shown);
    }
    for (int k = 0; k < plan->nb; k++)
        if (plan->acts[k].kind == ACT_ALWAYS)
            plan->always_used = true;
    return true;
}

