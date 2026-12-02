#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>

/*
 * make: a small make(1). Rebuilds targets whose prerequisites changed,
 * comparing file modification times (stat st_mtime, seconds).
 *
 *   make [-f file] [-C dir] [-n] [-s] [-k] [-i] [NAME=value ...] [target ...]
 *
 * Makefile syntax (a subset of GNU make):
 *   targets: prerequisites [; recipe]   then recipe lines starting with a tab
 *   %.o: %.c                            pattern rules ($* = stem)
 *   NAME = value   :=   ?=   +=          variables ($(NAME), ${NAME}, $X)
 *   $@ $< $^ $+ $? $*  $(@D) $(@F) ...   automatic variables
 *   $(VAR:.c=.o)  $(VAR:%.c=%.o)         substitution references
 *   $(wildcard) $(patsubst) $(subst) $(filter) $(filter-out) $(sort)
 *   $(addprefix) $(addsuffix) $(notdir) $(dir) $(basename) $(suffix)
 *   $(strip) $(words) $(word) $(firstword) $(lastword) $(if) $(error)
 *   $(warning) $(info) $(origin)
 *   .PHONY, include / -include, ifeq / ifneq / ifdef / ifndef / else / endif,
 *   export NAME[ = value], recipe prefixes @ (silent), - (ignore errors)
 *
 * Built-in rules (also without a Makefile: `make hello` builds hello.c):
 *   %.o: %.c    $(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<
 *   %.o: %.S    $(CC) $(ASFLAGS) $(CPPFLAGS) -c -o $@ $<
 *   %: %.c      $(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)
 * with CC = tcc, AR = tcc -ar.
 *
 * A recipe line without shell syntax runs directly (execvp); others run
 * through /bin/sh -c. Targets remade in this run count as newer than
 * anything else, so the one-second mtime resolution does not matter.
 */

#define MAX_DEPTH 64

/* ------------------------------------------------------------------ */
/* Strings                                                             */
/* ------------------------------------------------------------------ */

typedef struct
{
    char *data;
    size_t len, cap;
} str_t;

static void die(const char *fmt, ...);

static void s_reserve(str_t *s, size_t extra)
{
    if (s->len + extra + 1 <= s->cap)
        return;

    size_t cap = s->cap ? s->cap : 64;

    while (cap < s->len + extra + 1)
        cap *= 2;

    s->data = realloc(s->data, cap);

    if (!s->data)
        die("out of memory");

    s->cap = cap;
}

static void s_putn(str_t *s, const char *p, size_t n)
{
    s_reserve(s, n);
    memcpy(s->data + s->len, p, n);
    s->len += n;
    s->data[s->len] = '\0';
}

static void s_puts(str_t *s, const char *p)
{
    s_putn(s, p, strlen(p));
}

static void s_putc(str_t *s, char c)
{
    s_putn(s, &c, 1);
}

/* Appends a word, with a space before it unless s is empty. */
static void s_word(str_t *s, const char *p, size_t n)
{
    if (s->len)
        s_putc(s, ' ');

    s_putn(s, p, n);
}

/* The string (never NULL); the caller owns it. */
static char *s_take(str_t *s)
{
    if (!s->data)
        return strdup("");

    char *p = s->data;

    s->data = NULL;
    s->len = s->cap = 0;

    return p;
}

static char *xstrdup(const char *p)
{
    char *q = strdup(p);

    if (!q)
        die("out of memory");

    return q;
}

static char *xstrndup(const char *p, size_t n)
{
    char *q = strndup(p, n);

    if (!q)
        die("out of memory");

    return q;
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Trims in place, returns the start. */
static char *trim(char *p)
{
    while (is_space(*p))
        p++;

    size_t n = strlen(p);

    while (n > 0 && is_space(p[n - 1]))
        p[--n] = '\0';

    return p;
}

/* Next whitespace-separated word of *p; 0 at the end. */
static int next_word(const char **p, const char **start, size_t *len)
{
    const char *s = *p;

    while (is_space(*s))
        s++;

    if (!*s)
        return 0;

    const char *e = s;

    while (*e && !is_space(*e))
        e++;

    *start = s;
    *len = (size_t)(e - s);
    *p = e;

    return 1;
}

/* Matching close bracket for the one at p[-1] (open), or NULL. */
static const char *find_close(const char *p, char open, char close)
{
    int depth = 1;

    for (; *p; p++)
    {
        if (*p == open)
            depth++;
        else if (*p == close && --depth == 0)
            return p;
    }

    return NULL;
}

/* First c in p outside $( ) / ${ }, or NULL. */
static char *find_top(char *p, char c)
{
    int depth = 0;

    for (; *p; p++)
    {
        if (*p == '$' && (p[1] == '(' || p[1] == '{'))
        {
            depth++;
            p++;
        }
        else if ((*p == ')' || *p == '}') && depth > 0)
            depth--;
        else if (*p == c && depth == 0)
            return p;
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

static const char *cur_file;    /* makefile being read, for messages */
static int cur_line;

static void vmessage(const char *fmt, va_list ap)
{
    fflush(stdout);

    if (cur_file)
        fprintf(stderr, "make: %s:%d: ", cur_file, cur_line);
    else
        fprintf(stderr, "make: ");

    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
}

static void die(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vmessage(fmt, ap);
    va_end(ap);
    exit(2);
}

static void warn(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vmessage(fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

enum { ORIGIN_DEFAULT, ORIGIN_ENV, ORIGIN_FILE, ORIGIN_CMDLINE, ORIGIN_AUTO };

typedef struct var
{
    char *name;
    char *value;
    int recursive;      /* '=': expanded when used; ':=': already expanded */
    int origin;
    int exported;
    struct var *next;
} var_t;

static var_t *vars;

static var_t *var_find(const char *name)
{
    for (var_t *v = vars; v; v = v->next)
        if (strcmp(v->name, name) == 0)
            return v;

    return NULL;
}

/* Sets a variable unless one from a stronger origin exists (command line
   beats the makefile, which beats the environment and the defaults). */
static var_t *var_set(const char *name, const char *value, int recursive, int origin)
{
    var_t *v = var_find(name);

    if (v)
    {
        if (v->origin > origin && v->origin != ORIGIN_AUTO)
            return v;

        free(v->value);
    }
    else
    {
        v = calloc(1, sizeof(*v));

        if (!v)
            die("out of memory");

        v->name = xstrdup(name);
        v->next = vars;
        vars = v;
    }

    v->value = xstrdup(value);
    v->recursive = recursive;
    v->origin = origin;

    return v;
}

/* Automatic variables of the recipe being run. */
static struct
{
    const char *target;     /* $@ */
    const char *first;      /* $< */
    const char *all;        /* $^ (no duplicates) */
    const char *all_dup;    /* $+ */
    const char *newer;      /* $? */
    const char *stem;       /* $* */
} autos;

static const char *auto_var(char c)
{
    switch (c)
    {
    case '@': return autos.target;
    case '<': return autos.first;
    case '^': return autos.all;
    case '+': return autos.all_dup;
    case '?': return autos.newer;
    case '*': return autos.stem;
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Expansion                                                           */
/* ------------------------------------------------------------------ */

static void expand_into(str_t *out, const char *s, int depth);

static char *expand(const char *s)
{
    str_t out = { 0 };

    expand_into(&out, s, 0);

    return s_take(&out);
}

/* '%' pattern match: returns 1 and the stem if word matches pat. */
static int pat_match(const char *pat, const char *word, size_t wlen,
                     const char **stem, size_t *stem_len)
{
    const char *pct = strchr(pat, '%');

    if (!pct)
    {
        *stem = word;
        *stem_len = 0;
        return strlen(pat) == wlen && strncmp(pat, word, wlen) == 0;
    }

    size_t pre = (size_t)(pct - pat), post = strlen(pct + 1);

    if (wlen < pre + post || strncmp(word, pat, pre) != 0 ||
        strncmp(word + wlen - post, pct + 1, post) != 0)
        return 0;

    *stem = word + pre;
    *stem_len = wlen - pre - post;

    return 1;
}

/* repl with its first '%' replaced by the stem. */
static void pat_subst(str_t *out, const char *repl, const char *stem, size_t stem_len)
{
    const char *pct = strchr(repl, '%');

    if (!pct)
    {
        s_puts(out, repl);
        return;
    }

    s_putn(out, repl, (size_t)(pct - repl));
    s_putn(out, stem, stem_len);
    s_puts(out, pct + 1);
}

static void patsubst(str_t *out, const char *pat, const char *repl, const char *text)
{
    const char *p = text, *w, *stem;
    size_t n, stem_len;
    str_t tmp = { 0 };

    while (next_word(&p, &w, &n))
    {
        tmp.len = 0;

        if (pat_match(pat, w, n, &stem, &stem_len))
            pat_subst(&tmp, repl, stem, stem_len);
        else
            s_putn(&tmp, w, n);

        s_word(out, tmp.data, tmp.len);
    }

    free(tmp.data);
}

/* Shell-style glob: * ? [...] */
static int glob_match(const char *pat, const char *s)
{
    for (; *pat; pat++, s++)
    {
        if (*pat == '*')
        {
            while (pat[1] == '*')
                pat++;

            for (const char *t = s;; t++)
            {
                if (glob_match(pat + 1, t))
                    return 1;

                if (!*t)
                    return 0;
            }
        }

        if (!*s)
            return 0;

        if (*pat == '?')
            continue;

        if (*pat == '[')
        {
            const char *q = pat + 1;
            int neg = *q == '!' || *q == '^', ok = 0;

            if (neg)
                q++;

            for (; *q && *q != ']'; q++)
            {
                if (q[1] == '-' && q[2] && q[2] != ']')
                {
                    if (*s >= q[0] && *s <= q[2])
                        ok = 1;
                    q += 2;
                }
                else if (*q == *s)
                    ok = 1;
            }

            if (!*q || ok == neg)
                return 0;

            pat = q;
            continue;
        }

        if (*pat != *s)
            return 0;
    }

    return *s == '\0';
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* $(wildcard): patterns in the last path component only. */
static void wildcard(str_t *out, const char *text)
{
    const char *p = text, *w;
    size_t n;

    while (next_word(&p, &w, &n))
    {
        char *pat = xstrndup(w, n);
        struct stat st;

        if (!strpbrk(pat, "*?["))
        {
            if (stat(pat, &st) == 0)
                s_word(out, pat, n);
            free(pat);
            continue;
        }

        char *slash = strrchr(pat, '/');
        char *dir = slash ? xstrndup(pat, (size_t)(slash - pat + 1)) : xstrdup("");
        const char *base = slash ? slash + 1 : pat;
        DIR *d = opendir(slash ? (slash == pat ? "/" : dir) : ".");
        char **names = NULL;
        int count = 0, cap = 0;

        if (d)
        {
            struct dirent *e;

            while ((e = readdir(d)))
            {
                if (e->d_name[0] == '.' && base[0] != '.')
                    continue;

                if (!glob_match(base, e->d_name))
                    continue;

                if (count == cap)
                {
                    cap = cap ? cap * 2 : 16;
                    names = realloc(names, (size_t)cap * sizeof(char *));
                    if (!names)
                        die("out of memory");
                }

                str_t full = { 0 };

                s_puts(&full, dir);
                s_puts(&full, e->d_name);
                names[count++] = s_take(&full);
            }

            closedir(d);
        }

        qsort(names, (size_t)count, sizeof(char *), cmp_str);

        for (int i = 0; i < count; i++)
        {
            s_word(out, names[i], strlen(names[i]));
            free(names[i]);
        }

        free(names);
        free(dir);
        free(pat);
    }
}

/* Splits args at top-level commas into at most max pieces (the last one
   keeps its commas). Returns the count; pieces are not expanded. */
static int split_args(const char *s, char **args, int max)
{
    int count = 0, depth = 0;
    const char *start = s;

    for (const char *p = s;; p++)
    {
        if (*p == '(' || *p == '{')
            depth++;
        else if ((*p == ')' || *p == '}') && depth > 0)
            depth--;

        if (*p == '\0' || (*p == ',' && depth == 0 && count < max - 1))
        {
            args[count++] = xstrndup(start, (size_t)(p - start));

            if (*p == '\0')
                break;

            start = p + 1;
        }
    }

    return count;
}

/* Whether word (w, n) is one of the words in list (filter patterns). */
static int matches_any(const char *list, const char *w, size_t n)
{
    const char *p = list, *pw, *stem;
    size_t pn, stem_len;

    while (next_word(&p, &pw, &pn))
    {
        char *pat = xstrndup(pw, pn);
        int m = pat_match(pat, w, n, &stem, &stem_len);

        free(pat);

        if (m)
            return 1;
    }

    return 0;
}

static void call_function_into(str_t *out, const char *name, const char *rest, int depth)
{
    char *raw[3] = { 0 };
    char *a[3] = { 0 };
    int max = 1;

    if (!strcmp(name, "patsubst") || !strcmp(name, "subst") || !strcmp(name, "if"))
        max = 3;
    else if (!strcmp(name, "filter") || !strcmp(name, "filter-out") ||
             !strcmp(name, "addprefix") || !strcmp(name, "addsuffix") ||
             !strcmp(name, "word"))
        max = 2;

    int argc = split_args(rest, raw, max);

    /* $(if) expands only the branch it takes. */
    if (!strcmp(name, "if"))
    {
        char *cond = expand(raw[0]);
        int yes = trim(cond)[0] != '\0';

        free(cond);

        if (yes && argc > 1)
            expand_into(out, raw[1], depth + 1);
        else if (!yes && argc > 2)
            expand_into(out, raw[2], depth + 1);

        goto done;
    }

    for (int i = 0; i < argc; i++)
        a[i] = expand(raw[i]);

    for (int i = argc; i < 3; i++)
        a[i] = xstrdup("");

    const char *p, *w;
    size_t n;

    if (!strcmp(name, "wildcard"))
        wildcard(out, a[0]);
    else if (!strcmp(name, "patsubst"))
        patsubst(out, trim(a[0]), trim(a[1]), a[2]);
    else if (!strcmp(name, "subst"))
    {
        size_t flen = strlen(a[0]);
        const char *s = a[2];

        if (flen == 0)
            s_puts(out, s);
        else
        {
            const char *hit;

            while ((hit = strstr(s, a[0])))
            {
                s_putn(out, s, (size_t)(hit - s));
                s_puts(out, a[1]);
                s = hit + flen;
            }

            s_puts(out, s);
        }
    }
    else if (!strcmp(name, "filter") || !strcmp(name, "filter-out"))
    {
        int keep = !strcmp(name, "filter");

        for (p = a[1]; next_word(&p, &w, &n);)
            if (matches_any(a[0], w, n) == keep)
                s_word(out, w, n);
    }
    else if (!strcmp(name, "addprefix") || !strcmp(name, "addsuffix"))
    {
        int prefix = !strcmp(name, "addprefix");
        char *fix = trim(a[0]);

        for (p = a[1]; next_word(&p, &w, &n);)
        {
            if (out->len)
                s_putc(out, ' ');
            if (prefix)
                s_puts(out, fix);
            s_putn(out, w, n);
            if (!prefix)
                s_puts(out, fix);
        }
    }
    else if (!strcmp(name, "notdir") || !strcmp(name, "dir"))
    {
        int want_dir = !strcmp(name, "dir");

        for (p = a[0]; next_word(&p, &w, &n);)
        {
            size_t slash = n;

            while (slash > 0 && w[slash - 1] != '/')
                slash--;

            if (want_dir)
                slash ? s_word(out, w, slash) : s_word(out, "./", 2);
            else
                s_word(out, w + slash, n - slash);
        }
    }
    else if (!strcmp(name, "basename") || !strcmp(name, "suffix"))
    {
        int want_suffix = !strcmp(name, "suffix");

        for (p = a[0]; next_word(&p, &w, &n);)
        {
            size_t dot = n;

            while (dot > 0 && w[dot - 1] != '.' && w[dot - 1] != '/')
                dot--;

            if (dot == 0 || w[dot - 1] != '.')
            {
                if (!want_suffix)
                    s_word(out, w, n);
            }
            else if (want_suffix)
                s_word(out, w + dot - 1, n - dot + 1);
            else
                s_word(out, w, dot - 1);
        }
    }
    else if (!strcmp(name, "sort"))
    {
        char **words = NULL;
        int count = 0, cap = 0;

        for (p = a[0]; next_word(&p, &w, &n);)
        {
            if (count == cap)
            {
                cap = cap ? cap * 2 : 16;
                words = realloc(words, (size_t)cap * sizeof(char *));
                if (!words)
                    die("out of memory");
            }
            words[count++] = xstrndup(w, n);
        }

        qsort(words, (size_t)count, sizeof(char *), cmp_str);

        for (int i = 0; i < count; i++)
        {
            if (i == 0 || strcmp(words[i], words[i - 1]) != 0)
                s_word(out, words[i], strlen(words[i]));
        }

        for (int i = 0; i < count; i++)
            free(words[i]);
        free(words);
    }
    else if (!strcmp(name, "strip"))
    {
        for (p = a[0]; next_word(&p, &w, &n);)
            s_word(out, w, n);
    }
    else if (!strcmp(name, "words") || !strcmp(name, "firstword") ||
             !strcmp(name, "lastword") || !strcmp(name, "word"))
    {
        const char *text = !strcmp(name, "word") ? a[1] : a[0];
        int want = !strcmp(name, "word") ? atoi(a[0]) : !strcmp(name, "firstword") ? 1 : -1;
        int count = 0;
        const char *last = NULL;
        size_t last_n = 0;

        for (p = text; next_word(&p, &w, &n);)
        {
            count++;

            if (count == want)
            {
                s_putn(out, w, n);
                break;
            }

            last = w;
            last_n = n;
        }

        if (!strcmp(name, "words"))
        {
            char num[16];

            snprintf(num, sizeof(num), "%d", count);
            s_puts(out, num);
        }
        else if (want == -1 && last)
            s_putn(out, last, last_n);
    }
    else if (!strcmp(name, "origin"))
    {
        var_t *v = var_find(trim(a[0]));
        static const char *const names[] =
            { "default", "environment", "file", "command line", "automatic" };

        s_puts(out, v ? names[v->origin] : "undefined");
    }
    else if (!strcmp(name, "error"))
        die("*** %s.  Stop.", a[0]);
    else if (!strcmp(name, "warning"))
        warn("%s", a[0]);
    else if (!strcmp(name, "info"))
    {
        fflush(stderr);
        printf("%s\n", a[0]);
    }

done:
    for (int i = 0; i < 3; i++)
    {
        free(raw[i]);
        free(a[i]);
    }
}

/* Word lists start fresh: s_word must not see what is already in out. */
static void call_function(str_t *out, const char *name, const char *rest, int depth)
{
    str_t res = { 0 };

    call_function_into(&res, name, rest, depth);

    if (res.data)
        s_putn(out, res.data, res.len);

    free(res.data);
}

static const char *const functions[] =
{
    "wildcard", "patsubst", "subst", "filter", "filter-out", "addprefix",
    "addsuffix", "notdir", "dir", "basename", "suffix", "sort", "strip",
    "words", "word", "firstword", "lastword", "if", "origin", "error",
    "warning", "info", NULL
};

/* A variable reference: inner is what is between the brackets. */
static void expand_ref(str_t *out, const char *inner, int depth)
{
    /* Function call: a known name followed by a space. */
    const char *sp = inner;

    while (*sp && !is_space(*sp))
        sp++;

    if (*sp)
    {
        for (int i = 0; functions[i]; i++)
        {
            if (strlen(functions[i]) == (size_t)(sp - inner) &&
                strncmp(functions[i], inner, (size_t)(sp - inner)) == 0)
            {
                while (is_space(*sp))
                    sp++;

                call_function(out, functions[i], sp, depth);
                return;
            }
        }
    }

    char *name = expand(inner);
    char *subst = NULL;

    /* $(VAR:from=to) */
    char *colon = strchr(name, ':');

    if (colon && strchr(colon, '='))
    {
        *colon = '\0';
        subst = colon + 1;
    }

    /* $(@D), $(<F), ... */
    const char *value = NULL;
    char *tmp = NULL;

    if (strlen(name) == 2 && auto_var(name[0]) && (name[1] == 'D' || name[1] == 'F'))
    {
        const char *v = auto_var(name[0]);
        const char *slash = strrchr(v, '/');

        if (name[1] == 'D')
            tmp = slash ? xstrndup(v, slash == v ? 1 : (size_t)(slash - v)) : xstrdup(".");
        else
            tmp = xstrdup(slash ? slash + 1 : v);

        value = tmp;
    }
    else if (strlen(name) == 1 && auto_var(name[0]))
        value = auto_var(name[0]);

    str_t val = { 0 };

    if (value)
        s_puts(&val, value);
    else
    {
        var_t *v = var_find(name);

        if (v && v->recursive)
            expand_into(&val, v->value, depth + 1);
        else if (v)
            s_puts(&val, v->value);
    }

    if (subst)
    {
        char *eq = strchr(subst, '=');

        *eq = '\0';

        /* .c=.o means %.c=%.o */
        str_t from = { 0 }, to = { 0 };

        if (!strchr(subst, '%'))
            s_putc(&from, '%');
        s_puts(&from, subst);

        if (!strchr(subst, '%'))
            s_putc(&to, '%');
        s_puts(&to, eq + 1);

        str_t res = { 0 };

        patsubst(&res, from.data, to.data, val.data ? val.data : "");

        if (res.data)
            s_putn(out, res.data, res.len);

        free(res.data);
        free(from.data);
        free(to.data);
    }
    else if (val.data)
        s_puts(out, val.data);

    free(val.data);
    free(tmp);
    free(name);
}

static void expand_into(str_t *out, const char *s, int depth)
{
    if (depth > MAX_DEPTH)
        die("*** Recursive variable references itself (eventually).  Stop.");

    while (*s)
    {
        if (*s != '$')
        {
            const char *e = strchr(s, '$');
            size_t n = e ? (size_t)(e - s) : strlen(s);

            s_putn(out, s, n);
            s += n;
            continue;
        }

        s++;

        if (*s == '$')
        {
            s_putc(out, '$');
            s++;
        }
        else if (*s == '(' || *s == '{')
        {
            char close = *s == '(' ? ')' : '}';
            const char *end = find_close(s + 1, *s, close);

            if (!end)
                die("*** unterminated variable reference.  Stop.");

            char *inner = xstrndup(s + 1, (size_t)(end - s - 1));

            expand_ref(out, inner, depth);
            free(inner);
            s = end + 1;
        }
        else if (*s)
        {
            char name[2] = { *s, '\0' };

            expand_ref(out, name, depth);
            s++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Rules                                                               */
/* ------------------------------------------------------------------ */

typedef struct
{
    char **items;
    int count, cap;
} list_t;

static void list_add(list_t *l, char *item)
{
    if (l->count == l->cap)
    {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->items = realloc(l->items, (size_t)l->cap * sizeof(char *));

        if (!l->items)
            die("out of memory");
    }

    l->items[l->count++] = item;
}

enum { T_NEW, T_BUILDING, T_DONE };

typedef struct target
{
    char *name;
    list_t deps;
    list_t cmds;            /* raw, expanded when run */
    int has_cmds;
    int phony;
    int state;
    int failed;
    int remade;             /* recipe ran in this make */
    int exists;
    long mtime;
    char *stem;             /* $* of a pattern rule */
    list_t *recipe;         /* the commands used (own or a pattern rule's) */
    struct target *next;
} target_t;

typedef struct pattern
{
    char *target;           /* "%.o" */
    list_t deps;            /* "%.c" */
    list_t cmds;
    struct pattern *next;
} pattern_t;

static target_t *targets, *targets_tail;
static pattern_t *user_patterns, *user_tail;
static pattern_t *builtin_patterns, *builtin_tail;
static char *default_goal;

static target_t *target_find(const char *name)
{
    for (target_t *t = targets; t; t = t->next)
        if (strcmp(t->name, name) == 0)
            return t;

    return NULL;
}

static target_t *target_get(const char *name)
{
    target_t *t = target_find(name);

    if (t)
        return t;

    t = calloc(1, sizeof(*t));

    if (!t)
        die("out of memory");

    t->name = xstrdup(name);

    if (targets_tail)
        targets_tail->next = t;
    else
        targets = t;

    targets_tail = t;

    return t;
}

/* The makefile's pattern rules are tried before the built-in ones. */
static pattern_t *pattern_add(const char *target, int builtin)
{
    pattern_t *p = calloc(1, sizeof(*p));

    if (!p)
        die("out of memory");

    p->target = xstrdup(target);

    pattern_t **head = builtin ? &builtin_patterns : &user_patterns;
    pattern_t **tail = builtin ? &builtin_tail : &user_tail;

    if (*tail)
        (*tail)->next = p;
    else
        *head = p;

    *tail = p;

    return p;
}

/* ------------------------------------------------------------------ */
/* Reading makefiles                                                   */
/* ------------------------------------------------------------------ */

static void read_makefile(const char *path, int must_exist);

/* Conditional stack (ifeq ... endif). */
#define MAX_COND 32

typedef struct
{
    int active;         /* lines in this branch are used */
    int taken;          /* some branch was already taken */
    int parent_active;
} cond_t;

static cond_t conds[MAX_COND];

static int cond_depth;

static int cond_active(void)
{
    return cond_depth == 0 || conds[cond_depth - 1].active;
}

/* "(a,b)" or "'a' 'b'" / "\"a\" \"b\"" -> expanded a and b. */
static int parse_ifeq(char *arg, char **a, char **b)
{
    arg = trim(arg);

    if (*arg == '(')
    {
        size_t n = strlen(arg);

        if (arg[n - 1] != ')')
            return -1;

        arg[n - 1] = '\0';

        char *comma = find_top(arg + 1, ',');

        if (!comma)
            return -1;

        *comma = '\0';
        *a = expand(arg + 1);
        *b = expand(comma + 1);

        /* GNU make strips the space around the arguments here. */
        char *ta = xstrdup(trim(*a)), *tb = xstrdup(trim(*b));

        free(*a);
        free(*b);
        *a = ta;
        *b = tb;

        return 0;
    }

    char *parts[2];

    for (int i = 0; i < 2; i++)
    {
        arg = trim(arg);

        char q = *arg;

        if (q != '"' && q != '\'')
            return -1;

        char *end = strchr(arg + 1, q);

        if (!end)
            return -1;

        *end = '\0';
        parts[i] = arg + 1;
        arg = end + 1;
    }

    *a = expand(parts[0]);
    *b = expand(parts[1]);

    return 0;
}

/* Handles a conditional directive. Returns 1 if the line was one. */
static int conditional(char *line)
{
    char *word = line, *rest = line;

    while (*rest && !is_space(*rest) && *rest != '(')
        rest++;

    size_t n = (size_t)(rest - word);

    if (n == 4 && strncmp(word, "else", 4) == 0)
    {
        if (cond_depth == 0)
            die("*** extraneous 'else'.  Stop.");

        cond_t *c = &conds[cond_depth - 1];
        rest = trim(rest);

        /* else ifeq ... */
        int chained = *rest != '\0';

        if (c->taken || !c->parent_active)
        {
            c->active = 0;
            return 1;
        }

        if (!chained)
        {
            c->active = 1;
            c->taken = 1;
            return 1;
        }

        /* Evaluate the chained condition as a fresh one in this slot. */
        cond_depth--;

        int parent = c->parent_active;

        if (!conditional(rest))
            die("*** invalid 'else' syntax.  Stop.");

        conds[cond_depth - 1].parent_active = parent;
        return 1;
    }

    if (n == 5 && strncmp(word, "endif", 5) == 0)
    {
        if (cond_depth == 0)
            die("*** extraneous 'endif'.  Stop.");

        cond_depth--;
        return 1;
    }

    int kind;

    if (n == 4 && strncmp(word, "ifeq", 4) == 0)
        kind = 0;
    else if (n == 5 && strncmp(word, "ifneq", 5) == 0)
        kind = 1;
    else if (n == 5 && strncmp(word, "ifdef", 5) == 0)
        kind = 2;
    else if (n == 6 && strncmp(word, "ifndef", 6) == 0)
        kind = 3;
    else
        return 0;

    if (cond_depth == MAX_COND)
        die("*** conditionals nested too deeply.  Stop.");

    int parent = cond_active();
    int result = 0;

    if (parent)
    {
        if (kind <= 1)
        {
            char *a, *b;

            if (parse_ifeq(rest, &a, &b) != 0)
                die("*** invalid syntax in conditional.  Stop.");

            result = (strcmp(a, b) == 0) == (kind == 0);
            free(a);
            free(b);
        }
        else
        {
            char *name = expand(trim(rest));
            var_t *v = var_find(trim(name));

            result = (v && v->value[0]) == (kind == 2);
            free(name);
        }
    }

    conds[cond_depth].parent_active = parent;
    conds[cond_depth].active = parent && result;
    conds[cond_depth].taken = parent && result;
    cond_depth++;

    return 1;
}

static void assignment(char *name, char op, char *value, int origin)
{
    name = trim(name);
    value = trim(value);

    if (!*name)
        die("*** empty variable name.  Stop.");

    char *ename = expand(name);
    char *n = trim(ename);
    var_t *v = var_find(n);

    switch (op)
    {
    case ':':       /* := and ::= */
    {
        char *e = expand(value);

        var_set(n, e, 0, origin);
        free(e);
        break;
    }

    case '?':
        if (!v)
            var_set(n, value, 1, origin);
        break;

    case '+':
        if (!v)
            var_set(n, value, 1, origin);
        else
        {
            str_t s = { 0 };

            s_puts(&s, v->value);

            if (*value)
            {
                if (s.len)
                    s_putc(&s, ' ');

                if (v->recursive)
                    s_puts(&s, value);
                else
                {
                    char *e = expand(value);

                    s_puts(&s, e);
                    free(e);
                }
            }

            var_set(n, s.data ? s.data : "", v->recursive, origin > v->origin ? origin : v->origin);
            free(s.data);
        }
        break;

    default:
        var_set(n, value, 1, origin);
    }

    free(ename);
}

/* Parses "NAME op value" if line is an assignment. Returns 1 if it was. */
static int try_assignment(char *line, int origin, var_t **out)
{
    char *eq = find_top(line, '=');
    char *colon = find_top(line, ':');

    if (!eq || (colon && colon < eq - 2))
        return 0;

    /* ":" right before "=" (or "::=") is part of the operator. */
    if (colon && colon < eq && !(colon == eq - 1 || (colon == eq - 2 && eq[-1] == ':')))
        return 0;

    char op = '=';
    char *name_end = eq;

    if (eq > line && (eq[-1] == ':' || eq[-1] == '+' || eq[-1] == '?'))
    {
        op = eq[-1];
        name_end = eq - 1;

        if (op == ':' && name_end > line && name_end[-1] == ':')
            name_end--;
    }

    *eq = '\0';
    *name_end = '\0';
    assignment(line, op, eq + 1, origin);

    if (out)
    {
        char *n = expand(trim(line));

        *out = var_find(trim(n));
        free(n);
    }

    return 1;
}

/* The last rule line's targets and pattern rules: its recipe lines go to
   all of them. in_rule is cleared by any other kind of line. */
#define MAX_RULE_TARGETS 256

static target_t *rule_targets[MAX_RULE_TARGETS];
static pattern_t *rule_patterns[MAX_RULE_TARGETS];
static int rule_ntargets, rule_npatterns;
static int in_rule, rule_started;

static void add_recipe_line(const char *cmd)
{
    /* A second recipe for the same target replaces the first. */
    if (!rule_started)
    {
        for (int i = 0; i < rule_ntargets; i++)
        {
            target_t *t = rule_targets[i];

            if (t->has_cmds)
            {
                warn("warning: overriding recipe for target '%s'", t->name);

                for (int j = 0; j < t->cmds.count; j++)
                    free(t->cmds.items[j]);

                t->cmds.count = 0;
            }
        }

        rule_started = 1;
    }

    for (int i = 0; i < rule_ntargets; i++)
    {
        list_add(&rule_targets[i]->cmds, xstrdup(cmd));
        rule_targets[i]->has_cmds = 1;
    }

    for (int i = 0; i < rule_npatterns; i++)
        list_add(&rule_patterns[i]->cmds, xstrdup(cmd));
}

static void add_deps(list_t *deps, const char *names)
{
    const char *q = names, *w;
    size_t n;

    while (next_word(&q, &w, &n))
        if (!(n == 1 && w[0] == '|'))      /* order-only marker: plain deps here */
            list_add(deps, xstrndup(w, n));
}

static int ignored_special(const char *name)
{
    static const char *const names[] =
    {
        ".SUFFIXES", ".DEFAULT", ".SECONDARY", ".PRECIOUS", ".INTERMEDIATE",
        ".DELETE_ON_ERROR", ".SILENT", ".NOTPARALLEL", ".ONESHELL", ".POSIX",
        ".EXPORT_ALL_VARIABLES", NULL
    };

    for (int i = 0; names[i]; i++)
        if (strcmp(name, names[i]) == 0)
            return 1;

    return 0;
}

/* "targets: prerequisites [; recipe]", colon pointing at the ':'. */
static void rule(char *line, char *colon)
{
    *colon = '\0';

    char *rest = colon + 1;

    if (*rest == ':')
        rest++;         /* "::" treated as ":" */

    char *semi = find_top(rest, ';');
    char *inline_cmd = NULL;

    if (semi)
    {
        *semi = '\0';
        inline_cmd = semi + 1;
    }

    if (find_top(rest, '='))
    {
        warn("target-specific variables are not supported (line ignored)");
        return;
    }

    char *tnames = expand(line);
    char *dnames = expand(rest);
    const char *p, *w;
    size_t n;

    in_rule = 1;
    rule_started = 0;
    rule_ntargets = rule_npatterns = 0;

    for (p = tnames; next_word(&p, &w, &n);)
    {
        char *name = xstrndup(w, n);

        if (strcmp(name, ".PHONY") == 0)
        {
            const char *q = dnames, *dw;
            size_t dn;

            while (next_word(&q, &dw, &dn))
            {
                char *d = xstrndup(dw, dn);

                target_get(d)->phony = 1;
                free(d);
            }
        }
        else if (ignored_special(name))
            ;
        else if (rule_ntargets + rule_npatterns == MAX_RULE_TARGETS)
            die("*** too many targets in one rule.  Stop.");
        else if (strchr(name, '%'))
        {
            pattern_t *pr = pattern_add(name, 0);

            add_deps(&pr->deps, dnames);
            rule_patterns[rule_npatterns++] = pr;
        }
        else
        {
            target_t *t = target_get(name);

            add_deps(&t->deps, dnames);
            rule_targets[rule_ntargets++] = t;

            if (!default_goal && name[0] != '.')
                default_goal = xstrdup(name);
        }

        free(name);
    }

    if (inline_cmd)
        add_recipe_line(trim(inline_cmd));

    free(tnames);
    free(dnames);
}

static void read_makefile(const char *path, int must_exist)
{
    int fd = open(path, O_RDONLY);

    if (fd < 0)
    {
        if (must_exist)
            die("%s: %s", path, strerror(errno));
        return;
    }

    str_t text = { 0 };
    char buf[1024];
    int n;

    while ((n = read(fd, buf, sizeof(buf))) > 0)
        s_putn(&text, buf, (size_t)n);

    close(fd);

    const char *saved_file = cur_file;
    int saved_line = cur_line;
    char *p = text.data ? text.data : "";

    cur_file = path;
    cur_line = 0;
    in_rule = 0;

    while (*p)
    {
        /* One logical line. */
        str_t line = { 0 };
        int is_recipe = *p == '\t' && in_rule;

        for (;;)
        {
            char *nl = strchr(p, '\n');
            size_t len = nl ? (size_t)(nl - p) : strlen(p);

            cur_line++;

            if (len > 0 && p[len - 1] == '\r')
                len--;

            /* Continued with a backslash? (an even run of them is not) */
            size_t bs = 0;

            while (bs < len && p[len - 1 - bs] == '\\')
                bs++;

            int cont = bs % 2 == 1 && nl;

            if (cont)
            {
                if (is_recipe)
                {
                    s_putn(&line, p, len - 1);  /* shell joins the lines */
                }
                else
                {
                    size_t keep = len - 1;

                    while (keep > 0 && is_space(p[keep - 1]))
                        keep--;

                    s_putn(&line, p, keep);
                    s_putc(&line, ' ');
                }

                p = nl + 1;

                /* The next line's leading tab (recipe) or blanks go. */
                if (is_recipe && *p == '\t')
                    p++;
                else if (!is_recipe)
                    while (*p == ' ' || *p == '\t')
                        p++;

                continue;
            }

            s_putn(&line, p, len);
            p = nl ? nl + 1 : p + len;
            break;
        }

        char *l = line.data ? line.data : "";

        if (is_recipe)
        {
            if (cond_active())
                add_recipe_line(l + 1);

            free(line.data);
            continue;
        }

        /* Comments (outside recipes) */
        char *hash = strchr(l, '#');

        if (hash)
            *hash = '\0';

        char *t = trim(l);

        if (!*t)
        {
            free(line.data);
            continue;
        }

        if (conditional(t))
        {
            free(line.data);
            continue;
        }

        if (!cond_active())
        {
            free(line.data);
            continue;
        }

        in_rule = 0;

        if (strncmp(t, "include ", 8) == 0 || strncmp(t, "-include ", 9) == 0 ||
            strncmp(t, "sinclude ", 9) == 0)
        {
            int must = t[0] == 'i';
            char *names = expand(strchr(t, ' ') + 1);
            const char *q = names, *w;
            size_t wn;

            while (next_word(&q, &w, &wn))
            {
                char *name = xstrndup(w, wn);

                read_makefile(name, must);
                free(name);
            }

            free(names);
        }
        else if (strncmp(t, "export", 6) == 0 && (t[6] == '\0' || is_space(t[6])))
        {
            char *rest = t + 6;
            var_t *v = NULL;

            if (try_assignment(rest, ORIGIN_FILE, &v))
            {
                if (v)
                    v->exported = 1;
            }
            else
            {
                char *names = expand(rest);
                const char *q = names, *w;
                size_t wn;

                while (next_word(&q, &w, &wn))
                {
                    char *name = xstrndup(w, wn);
                    var_t *ev = var_find(name);

                    if (!ev)
                        ev = var_set(name, "", 1, ORIGIN_FILE);
                    ev->exported = 1;
                    free(name);
                }

                free(names);
            }
        }
        else if (strncmp(t, "override ", 9) == 0)
        {
            if (!try_assignment(t + 9, ORIGIN_CMDLINE, NULL))
                die("*** missing separator.  Stop.");
        }
        else if (strncmp(t, "define ", 7) == 0 || strcmp(t, "define") == 0)
            die("*** 'define' is not supported.  Stop.");
        else if (try_assignment(t, ORIGIN_FILE, NULL))
            ;
        else
        {
            char *colon = find_top(t, ':');

            if (!colon)
                die("*** missing separator.  Stop.");

            rule(t, colon);
        }

        free(line.data);
    }

    if (cond_depth > 0 && !saved_file)
        die("*** missing 'endif'.  Stop.");

    free(text.data);
    cur_file = saved_file;
    cur_line = saved_line;
}

/* ------------------------------------------------------------------ */
/* Running recipes                                                     */
/* ------------------------------------------------------------------ */

static int opt_dry_run, opt_silent, opt_keep_going, opt_ignore_errors;

/* Characters that need the shell. */
static int needs_shell(const char *cmd)
{
    return strpbrk(cmd, "|&;<>()$`\\\"'*?[]#~={}\n") != NULL;
}

static void export_vars(void)
{
    for (var_t *v = vars; v; v = v->next)
    {
        if (!v->exported)
            continue;

        char *val = v->recursive ? expand(v->value) : xstrdup(v->value);

        setenv(v->name, val, 1);
        free(val);
    }
}

/* Runs one command line. Returns its exit status (or 127 / 128+). */
static int run_command(const char *cmd)
{
    char **argv = NULL;
    char *copy = NULL;

    if (needs_shell(cmd))
    {
        argv = malloc(4 * sizeof(char *));

        if (!argv)
            die("out of memory");

        argv[0] = "sh";
        argv[1] = "-c";
        argv[2] = (char *)cmd;
        argv[3] = NULL;
    }
    else
    {
        int count = 0, cap = 8;

        copy = xstrdup(cmd);
        argv = malloc((size_t)cap * sizeof(char *));

        if (!argv)
            die("out of memory");

        for (char *p = copy; *p;)
        {
            while (is_space(*p))
                *p++ = '\0';

            if (!*p)
                break;

            if (count + 2 > cap)
            {
                cap *= 2;
                argv = realloc(argv, (size_t)cap * sizeof(char *));
                if (!argv)
                    die("out of memory");
            }

            argv[count++] = p;

            while (*p && !is_space(*p))
                p++;
        }

        argv[count] = NULL;

        if (count == 0)
        {
            free(argv);
            free(copy);
            return 0;
        }
    }

    fflush(stdout);
    fflush(stderr);

    int pid = fork();

    if (pid < 0)
    {
        warn("fork: %s", strerror(errno));
        free(argv);
        free(copy);
        return 127;
    }

    if (pid == 0)
    {
        if (!copy)          /* sh -c cmd */
            execv("/bin/sh", argv);
        else
            execvp(argv[0], argv);

        fprintf(stderr, "make: %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    int status = 0;

    if (waitpid(pid, &status, 0) < 0)
        status = 127;
#ifdef WEXITSTATUS
    else    /* a host build, for testing; RoxyOS returns the exit code */
        status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif

    free(argv);
    free(copy);

    return status;
}

/* Joins a list of names into "a b c"; dedup drops repeats ($^). */
static char *join(list_t *l, int dedup)
{
    str_t s = { 0 };

    for (int i = 0; i < l->count; i++)
    {
        int dup = 0;

        for (int j = 0; dedup && j < i; j++)
            if (strcmp(l->items[i], l->items[j]) == 0)
                dup = 1;

        if (!dup)
            s_word(&s, l->items[i], strlen(l->items[i]));
    }

    return s_take(&s);
}

static int run_recipe(target_t *t, list_t *cmds, char *newer)
{
    char *all = join(&t->deps, 1);
    char *all_dup = join(&t->deps, 0);
    int result = 0;

    autos.target = t->name;
    autos.first = t->deps.count ? t->deps.items[0] : "";
    autos.all = all;
    autos.all_dup = all_dup;
    autos.newer = newer;
    autos.stem = t->stem ? t->stem : "";

    for (int i = 0; i < cmds->count; i++)
    {
        char *cmd = expand(cmds->items[i]);
        char *c = cmd;
        int silent = opt_silent, ignore = opt_ignore_errors;

        for (;; c++)
        {
            if (*c == '@')
                silent = 1;
            else if (*c == '-')
                ignore = 1;
            else if (*c != '+' && !is_space(*c))
                break;
        }

        if (!*c)
        {
            free(cmd);
            continue;
        }

        if (!silent || opt_dry_run)
        {
            printf("%s\n", c);
            fflush(stdout);
        }

        if (opt_dry_run)
        {
            free(cmd);
            continue;
        }

        int status = run_command(c);

        if (status != 0)
        {
            fflush(stdout);
            fprintf(stderr, "make: *** [%s] Error %d%s\n", t->name, status,
                    ignore ? " (ignored)" : "");

            if (!ignore)
            {
                result = -1;
                free(cmd);
                break;
            }
        }

        free(cmd);
    }

    memset(&autos, 0, sizeof(autos));
    free(all);
    free(all_dup);

    return result;
}

/* ------------------------------------------------------------------ */
/* Updating targets                                                    */
/* ------------------------------------------------------------------ */

static void stat_target(target_t *t)
{
    struct stat st;

    t->exists = stat(t->name, &st) == 0;
    t->mtime = t->exists ? st.st_mtime : 0;
}

/* Whether a prerequisite exists or can be made (for pattern rules). */
static int can_make(const char *name)
{
    struct stat st;
    target_t *t = target_find(name);

    return (t && (t->has_cmds || t->deps.count || t->phony)) || stat(name, &st) == 0;
}

/* Finds a pattern rule for t; fills in its deps, recipe and stem. */
static list_t *find_pattern(target_t *t)
{
    size_t len = strlen(t->name);

    for (pattern_t *p = user_patterns ? user_patterns : builtin_patterns; p;
         p = p->next ? p->next : (p == user_tail ? builtin_patterns : NULL))
    {
        const char *stem;
        size_t stem_len;

        if (!p->cmds.count)
            continue;

        if (!pat_match(p->target, t->name, len, &stem, &stem_len) || stem_len == 0)
            continue;

        list_t deps = { 0 };
        int ok = 1;

        for (int i = 0; i < p->deps.count; i++)
        {
            str_t d = { 0 };

            pat_subst(&d, p->deps.items[i], stem, stem_len);

            char *name = s_take(&d);

            /* Not the target itself (%: %.c never matches foo.c -> foo.c). */
            if (strcmp(name, t->name) == 0 || !can_make(name))
                ok = 0;

            list_add(&deps, name);
        }

        if (!ok)
        {
            for (int i = 0; i < deps.count; i++)
                free(deps.items[i]);
            free(deps.items);
            continue;
        }

        /* The pattern's prerequisites come first ($<). */
        for (int i = 0; i < t->deps.count; i++)
            list_add(&deps, t->deps.items[i]);

        free(t->deps.items);
        t->deps = deps;
        t->stem = xstrndup(stem, stem_len);

        return &p->cmds;
    }

    return NULL;
}

static int update(const char *name, const char *parent, int depth)
{
    target_t *t = target_get(name);

    if (t->state == T_DONE)
        return t->failed ? -1 : 0;

    if (t->state == T_BUILDING)
    {
        warn("Circular %s <- %s dependency dropped.", parent ? parent : name, name);
        return 0;
    }

    if (depth > 200)
        die("*** dependencies nested too deeply at '%s'.  Stop.", name);

    t->state = T_BUILDING;

    list_t *cmds = t->has_cmds ? &t->cmds : NULL;

    if (!cmds && !t->phony)
        cmds = find_pattern(t);

    t->recipe = cmds;

    stat_target(t);

    if (!cmds && !t->exists && !t->phony && t->deps.count == 0)
    {
        t->state = T_DONE;
        t->failed = 1;

        if (parent)
            fprintf(stderr, "make: *** No rule to make target '%s', needed by '%s'.%s\n",
                    name, parent, opt_keep_going ? "" : "  Stop.");
        else
            fprintf(stderr, "make: *** No rule to make target '%s'.%s\n",
                    name, opt_keep_going ? "" : "  Stop.");

        return -1;
    }

    int failed = 0, need = t->phony || !t->exists;
    str_t newer = { 0 };

    for (int i = 0; i < t->deps.count; i++)
    {
        const char *dname = t->deps.items[i];

        if (update(dname, name, depth + 1) != 0)
        {
            failed = 1;

            if (!opt_keep_going)
                break;

            continue;
        }

        target_t *d = target_find(dname);

        if (d->remade || !d->exists || d->mtime > t->mtime || !t->exists)
        {
            need = 1;
            s_word(&newer, dname, strlen(dname));
        }
    }

    if (failed)
    {
        t->state = T_DONE;
        t->failed = 1;

        if (opt_keep_going)
            fprintf(stderr, "make: Target '%s' not remade because of errors.\n", name);

        free(newer.data);
        return -1;
    }

    if (need && cmds)
    {
        if (run_recipe(t, cmds, newer.data ? newer.data : "") != 0)
            t->failed = 1;

        t->remade = 1;
        stat_target(t);

        /* With -n nothing changed on disk, but dependents still rebuild. */
    }
    else if (need && t->deps.count)
        t->remade = 1;      /* no recipe: passes "changed" on */

    free(newer.data);
    t->state = T_DONE;

    return t->failed ? -1 : 0;
}

/* ------------------------------------------------------------------ */

static void builtin_rules(void)
{
    static const char *const rules[][3] =
    {
        { "%.o", "%.c", "$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<" },
        { "%.o", "%.S", "$(CC) $(ASFLAGS) $(CPPFLAGS) -c -o $@ $<" },
        { "%",   "%.c", "$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)" },
    };

    for (size_t i = 0; i < sizeof(rules) / sizeof(rules[0]); i++)
    {
        pattern_t *p = pattern_add(rules[i][0], 1);

        list_add(&p->deps, xstrdup(rules[i][1]));
        list_add(&p->cmds, xstrdup(rules[i][2]));
    }

    var_set("CC", "tcc", 1, ORIGIN_DEFAULT);
    var_set("AR", "tcc -ar", 1, ORIGIN_DEFAULT);
    var_set("ARFLAGS", "rcs", 1, ORIGIN_DEFAULT);
    var_set("RM", "rm -f", 1, ORIGIN_DEFAULT);
    var_set("MAKE", "make", 1, ORIGIN_DEFAULT);
    var_set("SHELL", "/bin/sh", 1, ORIGIN_DEFAULT);
}

static void usage(void)
{
    fprintf(stderr,
            "Usage: make [-f file] [-C dir] [-n] [-s] [-k] [-i] [NAME=value ...] [target ...]\n"
            "  -f file  read file instead of Makefile\n"
            "  -C dir   change to dir first\n"
            "  -n       print the commands without running them\n"
            "  -s       do not print the commands\n"
            "  -k       keep going after errors\n"
            "  -i       ignore errors in commands\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *makefile = NULL;
    list_t goals = { 0 };

    builtin_rules();

    /* The environment, as variables (the makefile may override them). */
    for (char **e = environ; e && *e; e++)
    {
        char *eq = strchr(*e, '=');

        if (eq && eq != *e)
        {
            char *name = xstrndup(*e, (size_t)(eq - *e));

            if (strcmp(name, "SHELL") != 0)
                var_set(name, eq + 1, 1, ORIGIN_ENV);
            free(name);
        }
    }

    for (int i = 1; i < argc; i++)
    {
        char *a = argv[i];

        if (a[0] == '-' && a[1])
        {
            for (int j = 1; a[j]; j++)
            {
                switch (a[j])
                {
                case 'n': opt_dry_run = 1; break;
                case 's': opt_silent = 1; break;
                case 'k': opt_keep_going = 1; break;
                case 'i': opt_ignore_errors = 1; break;
                case 'f':
                case 'C':
                {
                    const char *val = a[j + 1] ? a + j + 1 : (i + 1 < argc ? argv[++i] : NULL);

                    if (!val)
                        usage();

                    if (a[j] == 'f')
                        makefile = val;
                    else if (chdir(val) != 0)
                        die("*** %s: %s.  Stop.", val, strerror(errno));
                    else
                        printf("make: Entering directory '%s'\n", val);

                    goto next_arg;
                }
                default:
                    usage();
                }
            }
        }
        else if (strchr(a, '='))
        {
            char *copy = xstrdup(a);

            try_assignment(copy, ORIGIN_CMDLINE, NULL);
            free(copy);
        }
        else
            list_add(&goals, a);

    next_arg:;
    }

    struct stat st;

    if (makefile)
        read_makefile(makefile, 1);
    else if (stat("Makefile", &st) == 0)
        read_makefile("Makefile", 1);
    else if (stat("makefile", &st) == 0)
        read_makefile("makefile", 1);
    else if (goals.count == 0)
        die("*** No targets specified and no makefile found.  Stop.");

    export_vars();

    if (goals.count == 0)
    {
        if (!default_goal)
            die("*** No targets.  Stop.");

        list_add(&goals, default_goal);
    }

    int status = 0;

    for (int i = 0; i < goals.count; i++)
    {
        const char *g = goals.items[i];
        target_t *t = target_get(g);
        int before = t->state;

        if (update(g, NULL, 0) != 0)
        {
            status = 2;

            if (!opt_keep_going)
                break;

            continue;
        }

        if (before == T_NEW && !t->remade && !t->phony)
        {
            if (t->recipe)
                printf("make: '%s' is up to date.\n", g);
            else
                printf("make: Nothing to be done for '%s'.\n", g);
        }
        else if (t->phony && !t->has_cmds && !t->remade)
            printf("make: Nothing to be done for '%s'.\n", g);
    }

    return status;
}
