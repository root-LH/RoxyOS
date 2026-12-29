#ifndef USER_SH_EXPAND_H
#define USER_SH_EXPAND_H

#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sh_parse.h"

/*
 * What the shell's words stand for: variables, $(...), $((...)), then
 * splitting at $IFS, then file name patterns.
 */

static int last_status;             /* $? */
static int shell_pid;               /* $$ */
static int last_background;         /* $!, 0 = none yet */
static const char *shell_name = "sh";       /* $0 */
static char **params;               /* $1... */
static int param_count;
static int opt_errexit, opt_nounset, opt_trace, opt_noexec;

/* A word could not be expanded (message printed): its command is not run. */
static int expand_failed;

static arena_t work;                /* expanded words, for as long as their command runs */

/* The output of the commands, without the newlines at its end; malloc'ed (sh.c) */
static char *command_output(node_t *commands);

static char *copy_string(const char *s)
{
    return strcpy(xrealloc(NULL, strlen(s) + 1), s);
}

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

typedef struct var
{
    struct var *next;
    char *value;                /* NULL: exported, but not set */
    int exported;
    char name[];
} var_t;

#define VAR_BUCKETS 64

static var_t *vars[VAR_BUCKETS];

static var_t **var_slot(const char *name)
{
    unsigned int h = 0;

    for (const char *s = name; *s; s++)
        h = h * 31 + (unsigned char)*s;

    var_t **v = &vars[h % VAR_BUCKETS];

    while (*v && strcmp((*v)->name, name) != 0)
        v = &(*v)->next;

    return v;
}

static const char *var_get(const char *name)
{
    var_t *v = *var_slot(name);

    return v ? v->value : NULL;
}

static var_t *var_make(const char *name)
{
    var_t **slot = var_slot(name);

    if (!*slot)
    {
        var_t *v = xrealloc(NULL, sizeof(var_t) + strlen(name) + 1);

        v->next = NULL;
        v->value = NULL;
        v->exported = 0;
        strcpy(v->name, name);
        *slot = v;
    }

    return *slot;
}

static void var_set(const char *name, const char *value)
{
    var_t *v = var_make(name);
    char *copy = copy_string(value);    /* value may be the old one */

    free(v->value);
    v->value = copy;
}

static void var_unset(const char *name)
{
    var_t **slot = var_slot(name), *v = *slot;

    if (v)
    {
        *slot = v->next;
        free(v->value);
        free(v);
    }
}

/* The variables this process was started with */
static void import_environment(void)
{
    for (char **e = environ; e && *e; e++)
    {
        char *eq = strchr(*e, '=');

        if (!eq || !is_name(*e, (size_t)(eq - *e)))
            continue;

        char *name = copy_string(*e);

        name[eq - *e] = '\0';
        var_set(name, eq + 1);
        var_make(name)->exported = 1;
        free(name);
    }
}

/* Makes environ out of the exported variables, just before an exec. */
static void export_environment(void)
{
    size_t n = 0, room = 0;
    char **list = NULL;

    for (int i = 0; i < VAR_BUCKETS; i++)
    {
        for (var_t *v = vars[i]; v; v = v->next)
        {
            if (!v->exported || !v->value)
                continue;

            if (n + 2 > room)
                list = xrealloc(list, (room = 2 * room + 16) * sizeof(char *));

            list[n] = xrealloc(NULL, strlen(v->name) + strlen(v->value) + 2);
            sprintf(list[n++], "%s=%s", v->name, v->value);
        }
    }

    if (!list)
        list = xrealloc(NULL, sizeof(char *));

    list[n] = NULL;
    environ = list;
}

/* Values to put back later: "A=1 command", local */
typedef struct saved
{
    struct saved *next;
    char *value;
    int exported;
    char name[];
} saved_t;

static void save_var(saved_t **list, const char *name)
{
    saved_t *s = xrealloc(NULL, sizeof(saved_t) + strlen(name) + 1);
    var_t *v = *var_slot(name);

    s->value = v && v->value ? copy_string(v->value) : NULL;
    s->exported = v && v->exported;
    strcpy(s->name, name);
    s->next = *list;
    *list = s;
}

static void restore_vars(saved_t **list)
{
    while (*list)
    {
        saved_t *s = *list;

        *list = s->next;

        if (s->value)
            var_set(s->name, s->value);

        if (!s->value && !s->exported)
            var_unset(s->name);
        else
            var_make(s->name)->exported = s->exported;

        free(s->value);
        free(s);
    }
}

/* ------------------------------------------------------------------ */
/* $((...))                                                            */
/* ------------------------------------------------------------------ */

static const char *arith_pos;
static int arith_skip;              /* > 0: the side of ?: && || that does not count */
static int arith_depth;

static long long arith_assign(void);

static void arith_error(const char *what)
{
    if (!expand_failed)
    {
        fflush(stdout);
        fprintf(stderr, "sh: arithmetic: %s\n", what);
    }

    expand_failed = 1;
    arith_pos = "";
}

static void arith_space(void)
{
    while (*arith_pos == ' ' || *arith_pos == '\t' || *arith_pos == '\n')
        arith_pos++;
}

/* Takes the operator if it is next, and not the start of a longer one. */
static int arith_op(const char *op)
{
    size_t n = strlen(op);

    arith_space();

    if (strncmp(arith_pos, op, n) != 0)
        return 0;

    char next = arith_pos[n], last = op[n - 1];

    if (next == '=' && strchr("+-*/%&|^<>=!", last) && strcmp(op, "==") != 0 && strcmp(op, "!=") != 0 &&
        strcmp(op, "<=") != 0 && strcmp(op, ">=") != 0)
        return 0;

    if (n == 1 && next == last && strchr("&|<>", last))
        return 0;

    arith_pos += n;
    return 1;
}

static long long arith_var(const char *name)
{
    const char *s = var_get(name);
    char *end;

    if (!s || !*s)
        return 0;

    long long n = strtoll(s, &end, 0);

    while (*end == ' ' || *end == '\t' || *end == '\n')
        end++;

    if (*end)
        arith_error("a variable is not a number");

    return n;
}

static long long arith_set(const char *name, long long value)
{
    char text[24];

    if (!arith_skip && !expand_failed)
    {
        snprintf(text, sizeof(text), "%lld", value);
        var_set(name, text);
    }

    return value;
}

/* A name at the position, copied to name[64]. Returns 0 if there is none. */
static int arith_name(char *name)
{
    size_t n = 0;

    arith_space();

    if (!is_name_start((unsigned char)*arith_pos))
        return 0;

    while (is_name_char((unsigned char)arith_pos[n]))
        n++;

    if (n >= 64)
    {
        arith_error("name too long");
        return 0;
    }

    memcpy(name, arith_pos, n);
    name[n] = '\0';
    arith_pos += n;
    return 1;
}

static long long arith_unary(void)
{
    char name[64];
    long long n = 0;

    if (expand_failed)
        return 0;

    if (++arith_depth > 200)
    {
        arith_error("nested too deeply");
        arith_depth--;
        return 0;
    }

    arith_space();

    int c = *arith_pos;

    if ((c == '+' || c == '-') && arith_pos[1] == c)
    {
        const char *start = arith_pos;

        arith_pos += 2;

        if (arith_name(name))
            n = arith_set(name, (long long)((unsigned long long)arith_var(name) + (c == '+' ? 1 : -1)));
        else
        {
            /* --5 is 5 */
            arith_pos = start + 1;
            n = c == '+' ? arith_unary() : (long long)(0 - (unsigned long long)arith_unary());
        }
    }
    else if (c == '+' || c == '-' || c == '!' || c == '~')
    {
        arith_pos++;
        n = arith_unary();
        n = c == '-' ? (long long)(0 - (unsigned long long)n) : c == '!' ? !n : c == '~' ? ~n : n;
    }
    else if (c == '(')
    {
        arith_pos++;
        n = arith_assign();

        if (!arith_op(")"))
            arith_error("missing )");
    }
    else if (c >= '0' && c <= '9')
    {
        char *end;

        n = strtoll(arith_pos, &end, 0);
        arith_pos = end;

        if (is_name_char((unsigned char)*end))
            arith_error("bad number");
    }
    else if (arith_name(name))
    {
        n = arith_var(name);
        arith_space();
        c = *arith_pos;

        /* But "n--1", from "n-$x", is n - -1. */
        const char *after = arith_pos + 2;

        if ((c == '+' || c == '-') && arith_pos[1] == c)
        {
            while (is_blank(*after))
                after++;
        }

        if ((c == '+' || c == '-') && arith_pos[1] == c && *after != '(' && !is_name_char((unsigned char)*after))
        {
            arith_pos += 2;
            arith_set(name, (long long)((unsigned long long)n + (c == '+' ? 1 : -1)));
        }
    }
    else
        arith_error(*arith_pos ? "syntax error" : "a number is missing");

    arith_depth--;
    return n;
}

typedef enum
{
    A_MUL, A_DIV, A_MOD, A_ADD, A_SUB, A_SHL, A_SHR, A_LE, A_GE, A_LT, A_GT, A_EQ, A_NE,
    A_AND, A_XOR, A_OR, A_ANDAND, A_OROR,
} arith_op_t;

/* The two-letter ones come before the one-letter ones they begin with. */
static const struct { const char *text; int level; } arith_ops[] =
{
    [A_MUL] = { "*", 10 }, [A_DIV] = { "/", 10 }, [A_MOD] = { "%", 10 }, [A_ADD] = { "+", 9 }, [A_SUB] = { "-", 9 },
    [A_SHL] = { "<<", 8 }, [A_SHR] = { ">>", 8 }, [A_LE] = { "<=", 7 }, [A_GE] = { ">=", 7 }, [A_LT] = { "<", 7 },
    [A_GT] = { ">", 7 }, [A_EQ] = { "==", 6 }, [A_NE] = { "!=", 6 }, [A_AND] = { "&", 5 }, [A_XOR] = { "^", 4 },
    [A_OR] = { "|", 3 }, [A_ANDAND] = { "&&", 2 }, [A_OROR] = { "||", 1 },
};

#define ARITH_OPS (int)(sizeof(arith_ops) / sizeof(arith_ops[0]))

static long long arith_apply(int op, long long a, long long b)
{
    unsigned long long x = (unsigned long long)a, y = (unsigned long long)b;

    switch (op)
    {
        case A_MUL: return (long long)(x * y);
        case A_DIV:
        case A_MOD:
            if (b == 0)
            {
                if (!arith_skip)
                    arith_error("division by zero");

                return 0;
            }

            /* The processor cannot divide the smallest number by -1. */
            if (b == -1)
                return op == A_DIV ? (long long)(0 - x) : 0;

            return op == A_DIV ? a / b : a % b;
        case A_ADD: return (long long)(x + y);
        case A_SUB: return (long long)(x - y);
        case A_SHL: return (long long)(x << (b & 63));
        case A_SHR: return a >> (b & 63);
        case A_LE:  return a <= b;
        case A_GE:  return a >= b;
        case A_LT:  return a < b;
        case A_GT:  return a > b;
        case A_EQ:  return a == b;
        case A_NE:  return a != b;
        case A_AND: return a & b;
        case A_XOR: return a ^ b;
        default:    return a | b;
    }
}

static long long arith_binary(int level)
{
    long long a = arith_unary();

    while (!expand_failed)
    {
        int op = 0;

        while (op < ARITH_OPS && (arith_ops[op].level < level || !arith_op(arith_ops[op].text)))
            op++;

        if (op == ARITH_OPS)
            break;

        int skip = (op == A_ANDAND && !a) || (op == A_OROR && a);

        arith_skip += skip;

        long long b = arith_binary(arith_ops[op].level + 1);

        arith_skip -= skip;

        if (op == A_ANDAND)
            a = a && b;
        else if (op == A_OROR)
            a = a || b;
        else
            a = arith_apply(op, a, b);
    }

    return a;
}

static long long arith_choice(void)
{
    long long c = arith_binary(1);

    if (expand_failed || !arith_op("?"))
        return c;

    arith_skip += !c;

    long long a = arith_assign();

    arith_skip -= !c;

    if (!arith_op(":"))
    {
        arith_error("missing : after ?");
        return 0;
    }

    arith_skip += !!c;

    long long b = arith_choice();

    arith_skip -= !!c;
    return c ? a : b;
}

static long long arith_assign(void)
{
    static const struct { const char *text; int op; } ops[] =
    {
        { "<<=", A_SHL }, { ">>=", A_SHR }, { "*=", A_MUL }, { "/=", A_DIV }, { "%=", A_MOD }, { "+=", A_ADD },
        { "-=", A_SUB }, { "&=", A_AND }, { "^=", A_XOR }, { "|=", A_OR }, { "=", -1 },
    };
    const char *start = arith_pos;
    char name[64];

    if (++arith_depth > 200)
        arith_error("nested too deeply");

    if (!expand_failed && arith_name(name))
    {
        arith_space();

        for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
        {
            size_t n = strlen(ops[i].text);

            if (strncmp(arith_pos, ops[i].text, n) != 0 || (ops[i].op < 0 && arith_pos[1] == '='))
                continue;

            arith_pos += n;

            long long value = arith_assign();

            if (ops[i].op >= 0)
                value = arith_apply(ops[i].op, arith_var(name), value);

            arith_depth--;
            return arith_set(name, value);
        }

        arith_pos = start;
    }

    long long value = expand_failed ? 0 : arith_choice();

    arith_depth--;
    return value;
}

static long long arithmetic(const char *text)
{
    arith_pos = text;
    arith_skip = arith_depth = 0;
    arith_space();

    if (!*arith_pos)
        return 0;

    long long value = arith_assign();

    arith_space();

    if (*arith_pos)
        arith_error("syntax error");

    return value;
}

/* ------------------------------------------------------------------ */
/* File name patterns                                                  */
/* ------------------------------------------------------------------ */

/* In a pattern \c is a plain c. */

typedef struct
{
    char **items;
    size_t count, room;
} list_t;

static void list_add(list_t *l, const char *s)
{
    if (l->count + 1 >= l->room)
        l->items = xrealloc(l->items, (l->room = 2 * l->room + 16) * sizeof(char *));

    l->items[l->count++] = arena_copy(&work, s, strlen(s));
    l->items[l->count] = NULL;
}

static int has_pattern(const char *s)
{
    for (; *s; s++)
    {
        if (*s == '\\' && s[1])
            s++;
        else if (*s == '*' || *s == '?')
            return 1;
        else if (*s == '[' && s[1] && strchr(s + 2, ']'))
            return 1;
    }

    return 0;
}

static void remove_backslashes(char *s)
{
    char *out = s;

    for (; *s; s++)
    {
        if (*s == '\\' && s[1])
            s++;

        *out++ = *s;
    }

    *out = '\0';
}

/*
 * Matches the components of pattern below path (path[0..len), as typed so
 * far: "", "/", "src/") and adds what exists.
 */
static void glob_walk(list_t *found, char *path, size_t len, const char *pattern)
{
    const char *slash = strchr(pattern, '/');
    size_t clen = slash ? (size_t)(slash - pattern) : strlen(pattern);
    char *comp = xrealloc(NULL, clen + 1);
    struct stat st;

    memcpy(comp, pattern, clen);
    comp[clen] = '\0';
    path[len] = '\0';

    if (!has_pattern(comp))
    {
        remove_backslashes(comp);
        clen = strlen(comp);

        if (len + clen + 2 < PATH_MAX)
        {
            strcpy(path + len, comp);
            len += clen;

            if (slash)
            {
                path[len++] = '/';
                glob_walk(found, path, len, slash + 1);
            }
            else if (stat(path, &st) == 0)
                list_add(found, path);
        }

        free(comp);
        return;
    }

    DIR *dir = opendir(len ? path : ".");
    struct dirent *e;

    while (dir && (e = readdir(dir)) != NULL)
    {
        size_t nlen = strlen(e->d_name);

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 || len + nlen + 2 >= PATH_MAX)
            continue;

        /* Hidden names only for a pattern that starts with a dot. */
        if (fnmatch(comp, e->d_name, FNM_PERIOD) != 0)
            continue;

        strcpy(path + len, e->d_name);

        if (!slash)
            list_add(found, path);
        else if (e->d_type == DT_DIR)
        {
            path[len + nlen] = '/';
            glob_walk(found, path, len + nlen + 1, slash + 1);
        }
    }

    if (dir)
        closedir(dir);

    free(comp);
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Adds the sorted matches of pattern; returns how many. */
static size_t glob_word(list_t *found, const char *pattern)
{
    char path[PATH_MAX];
    size_t first = found->count, len = 0;

    while (*pattern == '/')
    {
        path[0] = '/';
        len = 1;
        pattern++;
    }

    glob_walk(found, path, len, pattern);

    if (found->count > first)
        qsort(found->items + first, found->count - first, sizeof(char *), compare_names);
    return found->count - first;
}

/* ------------------------------------------------------------------ */
/* Expansion                                                           */
/* ------------------------------------------------------------------ */

typedef enum
{
    E_FIELDS,       /* split, file names: arguments */
    E_STRING,       /* one text */
    E_PATTERN,      /* one text, with \ before what was quoted */
} expand_mode_t;

typedef struct
{
    expand_mode_t mode;
    const char *ifs;
    char *text, *quoted;        /* the field so far; which characters are quoted */
    size_t len, room;
    int present;                /* there is a field, maybe an empty one */
    int after_space;            /* the last field was ended by a space */
    list_t fields;
} expand_t;

static void put(expand_t *e, char c, int quoted)
{
    if (e->len + 1 >= e->room)
    {
        e->room = 2 * e->room + 64;
        e->text = xrealloc(e->text, e->room);
        e->quoted = xrealloc(e->quoted, e->room);
    }

    e->text[e->len] = c;
    e->quoted[e->len++] = (char)quoted;
    e->present = 1;
    e->after_space = 0;
}

/* The field with \ before quoted characters that mean something in a pattern */
static char *as_pattern(const expand_t *e)
{
    char *p = arena_alloc(&work, 2 * e->len + 1), *out = p;

    for (size_t i = 0; i < e->len; i++)
    {
        /* A backslash that came out of a variable stays one. */
        if ((e->quoted[i] && strchr("*?[]\\!^-", e->text[i])) || e->text[i] == '\\')
            *out++ = '\\';

        *out++ = e->text[i];
    }

    return p;
}

static void end_field(expand_t *e)
{
    int pattern = 0;

    for (size_t i = 0; i < e->len && !pattern; i++)
        pattern = !e->quoted[i] && strchr("*?[", e->text[i]) != NULL;

    if (pattern)
    {
        char *p = as_pattern(e);

        pattern = has_pattern(p) && glob_word(&e->fields, p) > 0;
    }

    if (!pattern)
    {
        if (e->len)
            e->text[e->len] = '\0';

        list_add(&e->fields, e->len ? e->text : "");
    }

    e->len = 0;
    e->present = 0;
}

/* A value: split unless quoted */
static void put_value(expand_t *e, const char *s, int quoted)
{
    if (quoted || e->mode != E_FIELDS)
    {
        for (; *s; s++)
            put(e, *s, quoted);

        if (quoted)
            e->present = 1;

        return;
    }

    for (; *s; s++)
    {
        if (!strchr(e->ifs, *s))
            put(e, *s, 0);
        else if (*s == ' ' || *s == '\t' || *s == '\n')
        {
            if (e->present)
            {
                end_field(e);
                e->after_space = 1;
            }
        }
        else
        {
            /* Any other separator ends a field, maybe an empty one; " :" is one separator. */
            if (e->present || !e->after_space)
                end_field(e);

            e->after_space = 0;
        }
    }
}

/* $1... for $@ and $* */
static void put_params(expand_t *e, int star, int quoted)
{
    for (int i = 0; i < param_count; i++)
    {
        if (i > 0)
        {
            if (e->mode != E_FIELDS || (star && quoted))
            {
                char sep = star ? *e->ifs : ' ';

                if (sep)
                    put(e, sep, quoted);
            }
            else if (e->present)
                end_field(e);
        }

        put_value(e, params[i], quoted);
    }

    if (star && quoted)
        e->present = 1;
}

/* The value of a parameter or variable, NULL if it is not set. num: room for a number */
static const char *param_value(const char *name, char num[24])
{
    int n;

    if (is_name_start((unsigned char)*name))
        return var_get(name);

    switch (*name)
    {
        case '?': n = last_status; break;
        case '$': n = shell_pid; break;
        case '#': n = param_count; break;
        case '!':
            if (!last_background)
                return NULL;

            n = last_background;
            break;
        case '-':
            snprintf(num, 24, "%s%s%s", opt_errexit ? "e" : "", opt_nounset ? "u" : "", opt_trace ? "x" : "");
            return num;
        case '@':
        case '*':
            return param_count ? "set" : NULL;
        case '0':
            if (!name[1])
                return shell_name;

        /* fall through */
        default:
            n = strlen(name) > 6 ? INT_MAX : atoi(name);
            return n >= 1 && n <= param_count ? params[n - 1] : NULL;
    }

    snprintf(num, 24, "%d", n);
    return num;
}

static void expand_parts(expand_t *e, const part_t *p, int in_value);

/* All of parts as one text */
static char *expand_text(const part_t *parts, expand_mode_t mode)
{
    const char *ifs = var_get("IFS");
    expand_t e = { .mode = mode, .ifs = ifs ? ifs : " \t\n" };

    expand_parts(&e, parts, 0);

    char *text = mode == E_PATTERN ? as_pattern(&e) : arena_copy(&work, e.len ? e.text : "", e.len);

    free(e.text);
    free(e.quoted);
    return text;
}

/* ${name%pattern} and the like: value without its shortest or longest match */
static char *trim(const char *value, const char *pattern, int op, int longest)
{
    size_t len = strlen(value);
    char *copy = arena_copy(&work, value, len);

    for (size_t i = 0; i <= len; i++)
    {
        /* The length of the piece to try */
        size_t n = longest ? len - i : i;
        int match;

        if (op == '%')
            match = fnmatch(pattern, copy + len - n, 0) == 0;
        else
        {
            char c = copy[n];

            copy[n] = '\0';
            match = fnmatch(pattern, copy, 0) == 0;
            copy[n] = c;
        }

        if (!match)
            continue;

        if (op == '#')
            return copy + n;

        copy[len - n] = '\0';
        break;
    }

    return copy;
}

static void expand_var(expand_t *e, const part_t *p)
{
    char num[24];
    int all = *p->text == '@' || *p->text == '*';
    const char *value = param_value(p->text, num);
    int missing = !value || (p->colon && !*value);

    if (p->op == 'l')
    {
        if (all)
            snprintf(num, sizeof(num), "%d", param_count);
        else
            snprintf(num, sizeof(num), "%d", value ? (int)strlen(value) : 0);

        put_value(e, num, p->quoted);
        return;
    }

    switch (p->op)
    {
        case '+':
            if (!missing)
                expand_parts(e, p->word, 1);

            e->present |= p->quoted;
            return;

        case '-':
            if (!missing)
                break;

            expand_parts(e, p->word, 1);
            e->present |= p->quoted;
            return;

        case '=':
            if (!missing)
                break;

            if (is_name_start((unsigned char)*p->text))
            {
                var_set(p->text, expand_text(p->word, E_STRING));
                value = var_get(p->text);
                break;
            }

        /* fall through */
        case '?':
            if (missing)
            {
                char *text = p->op == '?' ? expand_text(p->word, E_STRING) : "cannot be set";

                fflush(stdout);
                fprintf(stderr, "sh: %s: %s\n", p->text, *text ? text : "not set");
                expand_failed = 1;
                return;
            }
            break;

        case '%':
        case '#':
            if (value && !all)
                value = trim(value, expand_text(p->word, E_PATTERN), p->op, p->twice);
            break;
    }

    if (all)
    {
        put_params(e, *p->text == '*', p->quoted);
        return;
    }

    if (!value && opt_nounset && !p->op)
    {
        fflush(stdout);
        fprintf(stderr, "sh: %s: not set\n", p->text);
        expand_failed = 1;
    }

    put_value(e, value ? value : "", p->quoted);
}

/* in_value: the word of ${name-word}, whose plain text is split like a value */
static void expand_parts(expand_t *e, const part_t *p, int in_value)
{
    for (; p && !expand_failed; p = p->next)
    {
        char num[24], *output;

        switch (p->kind)
        {
            case P_TEXT:
                if (in_value)
                    put_value(e, p->text, p->quoted);
                else
                {
                    for (const char *s = p->text; *s; s++)
                        put(e, *s, p->quoted);

                    e->present |= p->quoted;
                }
                break;

            case P_VAR:
                expand_var(e, p);
                break;

            case P_COMMAND:
                output = command_output(p->body);
                put_value(e, output, p->quoted);
                free(output);
                break;

            case P_ARITH:
                snprintf(num, sizeof(num), "%lld", arithmetic(expand_text(p->word, E_STRING)));

                if (!expand_failed)
                    put_value(e, num, p->quoted);
                break;
        }
    }
}

/* ~ and ~/... at the start of a word: replaces that part. */
static const part_t *expand_tilde(expand_t *e, const part_t *p, part_t *rest)
{
    const char *home = var_get("HOME");

    if (!p || p->kind != P_TEXT || p->quoted || p->text[0] != '~' || !home || !*home ||
        !(p->text[1] == '/' || (!p->text[1] && !p->next)))
        return p;

    size_t len = strlen(home);

    /* HOME=/ : ~/x is /x. */
    if (p->text[1] && home[len - 1] == '/')
        len--;

    for (size_t i = 0; i < len; i++)
        put(e, home[i], 1);

    *rest = *p;
    rest->text++;
    return rest;
}

/* A word as one text: a variable's value, the text of << */
static char *expand_string(const word_t *w)
{
    expand_t e = { .mode = E_STRING };
    const char *ifs = var_get("IFS");
    part_t rest;

    e.ifs = ifs ? ifs : " \t\n";
    expand_parts(&e, expand_tilde(&e, w->parts, &rest), 0);

    char *text = arena_copy(&work, e.len ? e.text : "", e.len);

    free(e.text);
    free(e.quoted);
    return text;
}

/* "export A=$B": the value is not split, as in A=$B. Returns whether w is of that form. */
static int is_declaration(const word_t *w)
{
    const part_t *p = w->parts;
    const char *eq = p && p->kind == P_TEXT && !p->quoted ? strchr(p->text, '=') : NULL;

    return eq && is_name(p->text, (size_t)(eq - p->text));
}

/* The words as arguments: a NULL-terminated list in work, *count long */
static char **expand_words(const word_t *w, int *count)
{
    expand_t e = { .mode = E_FIELDS };
    int declares = 0;

    for (int i = 0; w && !expand_failed; w = w->next, i++)
    {
        if (i == 0)
        {
            const char *name = plain(w);

            declares = strcmp(name, "export") == 0 || strcmp(name, "local") == 0;
        }

        if (declares && is_declaration(w))
        {
            list_add(&e.fields, expand_string(w));
            continue;
        }

        const char *ifs = var_get("IFS");
        part_t rest;

        e.ifs = ifs ? ifs : " \t\n";
        e.after_space = 0;
        expand_parts(&e, expand_tilde(&e, w->parts, &rest), 0);

        if (e.present && !expand_failed)
            end_field(&e);
    }

    char **list = arena_alloc(&work, (e.fields.count + 1) * sizeof(char *));

    if (e.fields.count)
        memcpy(list, e.fields.items, e.fields.count * sizeof(char *));

    *count = (int)e.fields.count;
    free(e.fields.items);
    free(e.text);
    free(e.quoted);
    return list;
}

#endif
