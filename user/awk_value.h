#ifndef USER_AWK_VALUE_H
#define USER_AWK_VALUE_H

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <regex.h>
#include <stdarg.h>

#include "util.h"

/* awk's strings, values, arrays and regular expressions. */

static int source_line;         /* of the program, for messages; 0 = unknown */

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

static void die(const char *fmt, ...)
{
    va_list ap;

    fflush(stdout);
    fprintf(stderr, "awk: ");

    if (source_line)
        fprintf(stderr, "line %d: ", source_line);

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

/* ------------------------------------------------------------------ */
/* Strings: shared, counted, may hold '\0'                             */
/* ------------------------------------------------------------------ */

typedef struct
{
    unsigned int refs;
    size_t len, room;           /* room: for s, with the '\0' after it */
    char s[];
} str_t;

/* len bytes to be filled in */
static str_t *str_room(size_t len, size_t extra)
{
    str_t *s = xrealloc(NULL, sizeof(str_t) + len + extra + 1);

    s->refs = 1;
    s->len = len;
    s->room = len + extra + 1;
    s->s[len] = '\0';
    return s;
}

static str_t *str_new(const char *text, size_t len)
{
    str_t *s = str_room(len, 0);

    memcpy(s->s, text, len);
    return s;
}

static str_t *str_ref(str_t *s)
{
    s->refs++;
    return s;
}

static void str_drop(str_t *s)
{
    if (--s->refs == 0)
        free(s);
}

static str_t *empty_string(void)
{
    static str_t *empty;

    if (!empty)
        empty = str_new("", 0);

    return str_ref(empty);
}

/* A string that grows */
typedef struct
{
    str_t *s;
} buffer_t;

static void buffer_add(buffer_t *b, const char *text, size_t len)
{
    if (!b->s)
        b->s = str_room(0, len + 64);

    if (b->s->len + len + 1 > b->s->room)
    {
        b->s->room = 2 * (b->s->len + len) + 64;
        b->s = xrealloc(b->s, sizeof(str_t) + b->s->room);
    }

    memcpy(b->s->s + b->s->len, text, len);
    b->s->len += len;
    b->s->s[b->s->len] = '\0';
}

static str_t *buffer_take(buffer_t *b)
{
    str_t *s = b->s ? b->s : empty_string();

    b->s = NULL;
    return s;
}

/* ------------------------------------------------------------------ */
/* Values                                                              */
/* ------------------------------------------------------------------ */

typedef enum
{
    V_NONE,         /* never set: 0 and "" */
    V_NUM,
    V_STR,
    V_INPUT,        /* from the input: a number too if it looks like one, not checked yet */
    V_BOTH,         /* it does; num is set */
} value_kind_t;

typedef struct
{
    value_kind_t kind;
    double num;
    str_t *str;     /* but for V_NONE and V_NUM */
} value_t;

static value_t number(double num)
{
    return (value_t){ V_NUM, num, NULL };
}

/* Takes over the reference. */
static value_t string(str_t *s)
{
    return (value_t){ V_STR, 0, s };
}

static value_t input_value(const char *text, size_t len)
{
    return (value_t){ V_INPUT, 0, str_new(text, len) };
}

static value_t copy_value(const value_t *v)
{
    if (v->str)
        v->str->refs++;

    return *v;
}

static void drop_value(value_t *v)
{
    if (v->str)
        str_drop(v->str);

    v->str = NULL;
    v->kind = V_NONE;
}

/* *v = new, which it takes over */
static void set_value(value_t *v, value_t new)
{
    str_t *old = v->str;

    *v = new;

    if (old)
        str_drop(old);
}

/*
 * The number s begins with, decimal only; *end is where it stops (s
 * itself if there is none).
 */
static double scan_number(const char *s, const char **end)
{
    const char *p = s, *digits;
    double small = 0;
    int count, plain = 1, negative;

    while (isspace((unsigned char)*p))
        p++;

    const char *start = p;

    negative = *p == '-';

    if (*p == '+' || *p == '-')
        p++;

    for (digits = p; *p >= '0' && *p <= '9'; p++)
    {
        if (p - digits < 15)
            small = small * 10 + (*p - '0');
    }

    count = (int)(p - digits);

    if (*p == '.')
    {
        const char *fraction = ++p;

        while (*p >= '0' && *p <= '9')
            p++;

        count += (int)(p - fraction);
        plain = p == fraction;
    }

    if (count == 0)
    {
        *end = s;
        return 0;
    }

    if (*p == 'e' || *p == 'E')
    {
        const char *q = p + 1;

        if (*q == '+' || *q == '-')
            q++;

        if (*q >= '0' && *q <= '9')
        {
            while (*q >= '0' && *q <= '9')
                q++;

            p = q;
            plain = 0;
        }
    }

    *end = p;

    if (plain && count <= 15)
        return negative ? -small : small;

    /* strtod would go on with what is no number here, 0x1F. */
    char copy[64], *text = copy;
    size_t len = (size_t)(p - start);

    if (len >= sizeof(copy))
        text = xrealloc(NULL, len + 1);

    memcpy(text, start, len);
    text[len] = '\0';

    double num = strtod(text, NULL);

    if (text != copy)
        free(text);

    return num;
}

/* Decides whether input is a number too. */
static void check_input(value_t *v)
{
    if (v->kind != V_INPUT)
        return;

    const char *s = v->str->s, *end;
    double num = scan_number(s, &end);
    int is = end != s;

    while (isspace((unsigned char)*end))
        end++;

    v->kind = is && end == s + v->str->len ? V_BOTH : V_STR;
    v->num = num;
}

static double to_num(const value_t *v)
{
    const char *end;

    switch (v->kind)
    {
        case V_NONE: return 0;
        case V_NUM:
        case V_BOTH: return v->num;
        default:     return scan_number(v->str->s, &end);
    }
}

static int is_true(value_t *v)
{
    check_input(v);
    return v->kind == V_NUM || v->kind == V_BOTH ? v->num != 0 : v->kind == V_STR && v->str->len > 0;
}

/* Whole numbers are written as such, the others with format (OFMT, CONVFMT). */
static str_t *number_text(double num, const char *format)
{
    char text[400];
    int len;

    if (isnan(num))
        len = snprintf(text, sizeof(text), "%s", signbit(num) ? "-nan" : "+nan");
    else if (isinf(num))
        len = snprintf(text, sizeof(text), "%s", num < 0 ? "-inf" : "+inf");
    else if (num > -1e18 && num < 1e18 && num == (double)(long long)num)
    {
        long long n = (long long)num;
        unsigned long long u = n < 0 ? 0 - (unsigned long long)n : (unsigned long long)n;
        char *p = text + 24;

        while (u > 0xFFFFFFFF)
        {
            *--p = (char)('0' + u % 10);
            u /= 10;
        }

        unsigned int low = (unsigned int)u;

        do
            *--p = (char)('0' + low % 10);
        while (low /= 10);

        if (n < 0)
            *--p = '-';

        return str_new(p, (size_t)(text + 24 - p));
    }
    else if (num == trunc(num))
        len = snprintf(text, sizeof(text), "%.0f", num);
    else
        len = snprintf(text, sizeof(text), format, num);

    if (len >= (int)sizeof(text))
        len = sizeof(text) - 1;

    return str_new(text, (size_t)len);
}

/* A new reference to v as a string */
static str_t *to_str(const value_t *v, const char *format)
{
    if (v->str)
        return str_ref(v->str);

    return v->kind == V_NONE ? empty_string() : number_text(v->num, format);
}

/* ------------------------------------------------------------------ */
/* Arrays                                                              */
/* ------------------------------------------------------------------ */

typedef struct entry
{
    struct entry *chain;            /* in the same bucket */
    struct entry *prev, *next;      /* in the order they came */
    unsigned int hash;
    str_t *key;
    value_t value;
} entry_t;

typedef struct
{
    entry_t **buckets;
    size_t size, count;             /* size: a power of two, or 0 */
    entry_t *first, *last;
} array_t;

static unsigned int hash_text(const char *s, size_t len)
{
    unsigned int h = 2166136261u;

    for (size_t i = 0; i < len; i++)
        h = (h ^ (unsigned char)s[i]) * 16777619u;

    return h ^ (h >> 15);
}

static entry_t *array_find(const array_t *a, const str_t *key)
{
    if (!a->count)
        return NULL;

    unsigned int hash = hash_text(key->s, key->len);
    entry_t *e = a->buckets[hash & (a->size - 1)];

    while (e && (e->hash != hash || e->key->len != key->len || memcmp(e->key->s, key->s, key->len) != 0))
        e = e->chain;

    return e;
}

/* The element key, made if there is none */
static value_t *array_get(array_t *a, str_t *key)
{
    entry_t *e = array_find(a, key);

    if (e)
        return &e->value;

    if (a->count >= a->size)
    {
        size_t size = a->size ? 2 * a->size : 16;

        free(a->buckets);
        a->buckets = xrealloc(NULL, size * sizeof(entry_t *));
        memset(a->buckets, 0, size * sizeof(entry_t *));
        a->size = size;

        for (e = a->first; e; e = e->next)
        {
            entry_t **b = &a->buckets[e->hash & (size - 1)];

            e->chain = *b;
            *b = e;
        }
    }

    e = xrealloc(NULL, sizeof(*e));
    e->hash = hash_text(key->s, key->len);
    e->key = str_ref(key);
    e->value = (value_t){ V_NONE, 0, NULL };

    entry_t **b = &a->buckets[e->hash & (a->size - 1)];

    e->chain = *b;
    *b = e;
    e->next = NULL;
    e->prev = a->last;

    if (a->last)
        a->last->next = e;
    else
        a->first = e;

    a->last = e;
    a->count++;
    return &e->value;
}

static void array_delete(array_t *a, const str_t *key)
{
    entry_t *e = array_find(a, key);

    if (!e)
        return;

    entry_t **b = &a->buckets[e->hash & (a->size - 1)];

    while (*b != e)
        b = &(*b)->chain;

    *b = e->chain;
    *(e->prev ? &e->prev->next : &a->first) = e->next;
    *(e->next ? &e->next->prev : &a->last) = e->prev;
    a->count--;
    str_drop(e->key);
    drop_value(&e->value);
    free(e);
}

static void array_clear(array_t *a)
{
    for (entry_t *e = a->first, *next; e; e = next)
    {
        next = e->next;
        str_drop(e->key);
        drop_value(&e->value);
        free(e);
    }

    free(a->buckets);
    memset(a, 0, sizeof(*a));
}

/* a[key] = value, which it takes over */
static void array_set(array_t *a, const char *key, value_t value)
{
    str_t *k = str_new(key, strlen(key));

    set_value(array_get(a, k), value);
    str_drop(k);
}

static void array_set_number(array_t *a, size_t key, value_t value)
{
    str_t *k = number_text((double)key, "");

    set_value(array_get(a, k), value);
    str_drop(k);
}

/* ------------------------------------------------------------------ */
/* Regular expressions                                                 */
/* ------------------------------------------------------------------ */

typedef struct
{
    str_t *source;
    char *literal;          /* the text it stands for, if it has no operators */
    size_t literal_len;
    int compiled;
    regex_t re;
} awk_regex_t;

/* The character of the escape after the backslash at *p, or -1. *p: after it */
static int read_escape(const char **p)
{
    static const char names[] = "abfnrtv", values[] = "\a\b\f\n\r\t\v";
    const char *s = *p + 1, *name = *s ? strchr(names, *s) : NULL;
    int n = 0;

    if (name)
    {
        *p = s + 1;
        return values[name - names];
    }

    if (*s < '0' || *s > '7')
        return -1;

    for (int i = 0; i < 3 && *s >= '0' && *s <= '7'; i++)
        n = n * 8 + *s++ - '0';

    *p = s;
    return n & 0xFF;
}

/* Copies [...] at *p, where awk has \] and the like and POSIX does not. */
static void convert_bracket(const char **p, buffer_t *out)
{
    const char *s = *p + 1;
    buffer_t body = { 0 };
    int close = 0, minus = 0, negate = *s == '^';

    s += negate;

    for (int first = 1; *s && (*s != ']' || first); first = 0)
    {
        if (*s == '[' && (s[1] == ':' || s[1] == '.' || s[1] == '='))
        {
            const char *end = s + 2;

            while (*end && !(*end == s[1] && end[1] == ']'))
                end++;

            if (*end)
            {
                buffer_add(&body, s, (size_t)(end + 2 - s));
                s = end + 2;
                continue;
            }
        }

        if (*s != '\\' || !s[1])
        {
            close |= *s == ']';

            if (*s != ']')
                buffer_add(&body, s, 1);

            s++;
            continue;
        }

        int c = read_escape(&s);

        if (c < 0)
        {
            c = (unsigned char)s[1];
            s += 2;
        }

        char ch = (char)c;

        /* These two count as operators unless they come first and last. */
        if (ch == ']')
            close = 1;
        else if (ch == '-')
            minus = 1;
        else
            buffer_add(&body, &ch, 1);
    }

    if (!*s)
        die("missing ] in /%s/", *p);

    str_t *text = buffer_take(&body);

    /* [^] alone cannot be written, and [^...] with nothing but - is fine. */
    buffer_add(out, "[^", negate ? 2 : 1);
    buffer_add(out, "]", (size_t)close);

    /* "[\^x]": not the ^ of "none of" */
    if (!negate && !close && text->s[0] == '^')
    {
        if (text->len == 1 && !minus)
        {
            out->s->len--;
            buffer_add(out, "\\^", 2);
            str_drop(text);
            *p = s + 1;
            return;
        }

        buffer_add(out, text->s + 1, text->len - 1);
        buffer_add(out, "^", 1);
    }
    else
        buffer_add(out, text->s, text->len);

    buffer_add(out, "-", (size_t)minus);
    buffer_add(out, "]", 1);
    str_drop(text);
    *p = s + 1;
}

static int is_interval(const char *s)
{
    if (!isdigit((unsigned char)*++s))
        return 0;

    while (isdigit((unsigned char)*s))
        s++;

    if (*s == ',')
        s++;

    while (isdigit((unsigned char)*s))
        s++;

    return *s == '}';
}

static void compile_regex(awk_regex_t *r, str_t *source)
{
    buffer_t posix = { 0 }, literal = { 0 };
    const char *s = source->s;
    int plain = 1, start = 1;       /* start: nothing there yet that * could repeat */

    r->source = str_ref(source);
    r->literal = NULL;
    r->compiled = 0;

    while (*s)
    {
        int c = (unsigned char)*s, was_start = start;

        start = 0;

        if (c == '\\' && s[1])
        {
            c = read_escape(&s);

            if (c < 0)
            {
                c = (unsigned char)s[1];
                s += 2;

                /* \y is the edge of a word; \B \< \> \w ... are the same in regcomp. */
                if (strchr("yB<>wWsS`'", c))
                {
                    char op[2] = { '\\', c == 'y' ? 'b' : (char)c };

                    buffer_add(&posix, op, 2);
                    plain = 0;
                    start = strchr("yB<", c) != NULL;
                    continue;
                }
            }
        }
        else if (c == '[')
        {
            convert_bracket(&s, &posix);
            plain = 0;
            continue;
        }
        else if (strchr("^$.()|*+?{", c))
        {
            s++;
            start = c == '(' || c == '|' || c == '^';

            /* An operator with nothing to work on is an ordinary character. */
            if (!(c == '{' && !is_interval(s - 1)) && !(was_start && strchr("*+?{", c)))
            {
                size_t len = c == '{' ? strcspn(s, "}") + 2 : 1;

                buffer_add(&posix, s - 1, len);
                s += len - 1;
                plain = 0;
                continue;
            }

            start = 0;
        }
        else
            s++;

        char ch = (char)c;

        buffer_add(&literal, &ch, 1);

        if (strchr("\\^$.[]()|*+?{}", c))
            buffer_add(&posix, "\\", 1);

        buffer_add(&posix, &ch, 1);
    }

    str_t *text = buffer_take(&posix), *copy = buffer_take(&literal);

    if (plain && copy->len)
    {
        r->literal = xrealloc(NULL, copy->len + 1);
        memcpy(r->literal, copy->s, copy->len + 1);
        r->literal_len = copy->len;
    }
    else
    {
        int error = regcomp(&r->re, text->s, REG_EXTENDED);

        if (error)
        {
            char message[80];

            regerror(error, NULL, message, sizeof(message));
            die("/%s/: %s", source->s, message);
        }

        r->compiled = 1;
    }

    str_drop(text);
    str_drop(copy);
}

static void free_regex(awk_regex_t *r)
{
    if (r->source)
        str_drop(r->source);

    if (r->compiled)
        regfree(&r->re);

    free(r->literal);
    memset(r, 0, sizeof(*r));
}

/* The regular expression that s holds, kept for the next time */
static awk_regex_t *dynamic_regex(str_t *s)
{
    static awk_regex_t cache[64];
    awk_regex_t *r = &cache[hash_text(s->s, s->len) % 64];

    if (!r->source || r->source->len != s->len || memcmp(r->source->s, s->s, s->len) != 0)
    {
        free_regex(r);
        compile_regex(r, s);
    }

    return r;
}

static const char *find_text(const char *s, size_t len, const char *what, size_t what_len)
{
    if (what_len == 0)
        return s;

    for (const char *end = s + len; (size_t)(end - s) >= what_len; s++)
    {
        s = memchr(s, *what, (size_t)(end - s) - what_len + 1);

        if (!s || memcmp(s, what, what_len) == 0)
            return s;
    }

    return NULL;
}

/* Finds r in s[from..len). Returns 1 and the offsets from s in m[count] (count >= 1). */
static int find_regex(const awk_regex_t *r, const char *s, size_t from, size_t len, size_t count, regmatch_t *m)
{
    if (r->literal)
    {
        const char *p = find_text(s + from, len - from, r->literal, r->literal_len);

        if (!p)
            return 0;

        for (size_t i = 1; i < count; i++)
            m[i].rm_so = m[i].rm_eo = -1;

        m[0].rm_so = p - s;
        m[0].rm_eo = m[0].rm_so + (regoff_t)r->literal_len;
        return 1;
    }

    m[0].rm_so = (regoff_t)from;
    m[0].rm_eo = (regoff_t)len;
    return regexec(&r->re, s, count, m, REG_STARTEND | (from ? REG_NOTBOL : 0)) == 0;
}

static int has_match(const awk_regex_t *r, const str_t *s)
{
    if (r->literal)
        return find_text(s->s, s->len, r->literal, r->literal_len) != NULL;

    regmatch_t m = { 0, (regoff_t)s->len };

    return regexec(&r->re, s->s, 0, &m, REG_STARTEND) == 0;
}

#endif
