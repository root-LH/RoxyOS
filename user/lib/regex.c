#include <ctype.h>
#include <regex.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * The pattern becomes a tree, the tree a program for a machine that is in
 * many states at once (Thompson's NFA), so matching takes time in
 * proportion to text length * program size, whatever the pattern.
 *
 * That finds where the match is. Where the groups are is worked out
 * afterwards from the tree, by POSIX's rule: going left to right each part
 * takes as much as it can while the rest still matches (dissect()).
 *
 * \1 cannot be matched that way. Patterns with it are tried by
 * backtracking (backtrack()), which can take very long for odd patterns.
 */

enum
{
    /* program and tree */
    CHAR, SET, ANY, ASSERT, BACKREF,
    /* program only */
    SPLIT, JUMP, MARK, AGAIN, SAVE, MATCH,
    /* tree only */
    GROUP, CAT, ALT, REPEAT,
};

enum { LINE_START, LINE_END, WORD_START, WORD_END, WORD_EDGE, NOT_WORD_EDGE, TEXT_START, TEXT_END };

typedef struct
{
    int op;
    int x, y;               /* CHAR: byte; SET: index; SPLIT, JUMP: targets; SAVE: slot; ... */
} inst_t;

typedef struct node
{
    int op;
    int x;                  /* CHAR: byte; SET: index; ASSERT: which; GROUP, BACKREF: number */
    int min, max;           /* REPEAT; max -1: no limit */
    int groups;             /* there are groups inside */
    int start, end;         /* its program */
    struct node *child;     /* GROUP, REPEAT: what is inside; CAT, ALT: the first part */
    struct node *next;      /* the next part of a CAT or ALT */
    struct node *all;       /* every node, to free them */
} node_t;

typedef unsigned char set_t[32];

#define MAX_PROGRAM 100000
#define MAX_DEPTH   30000       /* backtrack() calls inside each other (8 MB of stack) */
#define MAX_NESTING 500         /* ( inside ( */

typedef struct { int pc; regoff_t start; } thread_t;

typedef struct
{
    int flags;
    node_t *tree, *nodes;
    inst_t *prog;
    int len, room;
    set_t *sets;
    int nsets;
    int groups, loops, has_backref;
    int anchored;               /* can match only at the start of the text */
    unsigned char first[256];   /* the bytes a match can begin with */
    int can_be_empty;           /* first says nothing */

    /* Working memory of regexec */
    thread_t *now, *after;
    int *seen, *stack;          /* seen[pc] == round: already in the list */
    int round;
} program_t;

/* The text of one regexec call. */
typedef struct
{
    program_t *p;
    const unsigned char *s;
    regoff_t begin, end;
    int flags;

    regmatch_t *groups;         /* being filled in; [0] is the match */

    regoff_t *slots, *best, *marks;     /* backtrack() */
    int depth, too_deep;
} text_t;

/* ------------------------------------------------------------------ */
/* Parsing                                                             */
/* ------------------------------------------------------------------ */

typedef struct
{
    program_t *p;
    const char *s;
    int extended, error, nesting;
    int open_groups;            /* BRE: inside \( */
    unsigned closed;            /* groups 1..9 that have ended: \1 may refer to them */
} parser_t;

static node_t *new_node(parser_t *ps, int op, int x)
{
    node_t *n = calloc(1, sizeof(*n));

    if (!n)
    {
        ps->error = REG_ESPACE;
        return NULL;
    }

    n->op = op;
    n->x = x;
    n->all = ps->p->nodes;
    ps->p->nodes = n;
    return n;
}

static void set_add(unsigned char *set, int c)
{
    set[c >> 3] |= (unsigned char)(1 << (c & 7));
}

static int set_has(const unsigned char *set, int c)
{
    return set[c >> 3] >> (c & 7) & 1;
}

static int is_word(int c)
{
    return isalnum(c) || c == '_';
}

#define NOT_NEWLINE 2       /* for negate: and without the newline */

static node_t *new_set(parser_t *ps, set_t set, int negate)
{
    program_t *p = ps->p;
    set_t *grown = realloc(p->sets, (size_t)(p->nsets + 1) * sizeof(set_t));

    if (!grown)
    {
        ps->error = REG_ESPACE;
        return NULL;
    }

    p->sets = grown;

    if (p->flags & REG_ICASE)
    {
        for (int c = 'a'; c <= 'z'; c++)
        {
            if (set_has(set, c) || set_has(set, toupper(c)))
            {
                set_add(set, c);
                set_add(set, toupper(c));
            }
        }
    }

    for (int i = 0; negate && i < 32; i++)
        set[i] = (unsigned char)~set[i];

    /* [^a] does not match a newline then; \W and \S do. */
    if (negate == NOT_NEWLINE)
        set['\n' >> 3] &= (unsigned char)~(1 << ('\n' & 7));

    memcpy(p->sets[p->nsets], set, sizeof(set_t));
    return new_node(ps, SET, p->nsets++);
}

static int add_class(unsigned char *set, const char *name, size_t len)
{
    static const struct { const char *name; int (*is)(int); } classes[] =
    {
        { "alnum", isalnum }, { "alpha", isalpha }, { "blank", isblank }, { "cntrl", iscntrl },
        { "digit", isdigit }, { "graph", isgraph }, { "lower", islower }, { "print", isprint },
        { "punct", ispunct }, { "space", isspace }, { "upper", isupper }, { "xdigit", isxdigit },
        { "word",  is_word },
    };

    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
    {
        if (strlen(classes[i].name) == len && memcmp(classes[i].name, name, len) == 0)
        {
            for (int c = 0; c < 256; c++)
            {
                if (classes[i].is(c))
                    set_add(set, c);
            }

            return 1;
        }
    }

    return 0;
}

/* A character of a bracket expression, or [.x.] or [=x=]. -1 after an error. */
static int bracket_char(parser_t *ps)
{
    const char *s = ps->s;

    if (s[0] == '[' && (s[1] == '.' || s[1] == '='))
    {
        if (!s[2] || s[3] != s[1] || s[4] != ']')
        {
            ps->error = REG_ECOLLATE;
            return -1;
        }

        ps->s += 5;
        return (unsigned char)s[2];
    }

    ps->s++;
    return (unsigned char)*s;
}

/* After the '['. */
static node_t *parse_bracket(parser_t *ps)
{
    set_t set;
    int negate = *ps->s != '^' ? 0 : ps->p->flags & REG_NEWLINE ? NOT_NEWLINE : 1;

    memset(set, 0, sizeof(set));

    if (negate)
        ps->s++;

    for (int first = 1; first || *ps->s != ']'; first = 0)
    {
        if (!*ps->s)
        {
            ps->error = REG_EBRACK;
            return NULL;
        }

        if (ps->s[0] == '[' && ps->s[1] == ':')
        {
            const char *end = strstr(ps->s + 2, ":]");

            if (!end || !add_class(set, ps->s + 2, (size_t)(end - ps->s - 2)))
            {
                ps->error = end ? REG_ECTYPE : REG_EBRACK;
                return NULL;
            }

            ps->s = end + 2;
            continue;
        }

        int from = bracket_char(ps), to = from;

        if (from >= 0 && ps->s[0] == '-' && ps->s[1] && ps->s[1] != ']')
        {
            ps->s++;
            to = bracket_char(ps);
        }

        if (from < 0 || to < 0)
            return NULL;

        if (to < from)
        {
            ps->error = REG_ERANGE;
            return NULL;
        }

        for (int c = from; c <= to; c++)
            set_add(set, c);
    }

    ps->s++;
    return new_set(ps, set, negate);
}

/* Whether an operator (its letter without the \ that BRE wants) is at s. */
static int at_op(const parser_t *ps, const char *s, int op)
{
    return ps->extended ? *s == op : s[0] == '\\' && s[1] == op;
}

static void skip_op(parser_t *ps)
{
    ps->s += ps->extended ? 1 : 2;
}

/* Whether a branch ends here. */
static int at_branch_end(const parser_t *ps)
{
    return !*ps->s || at_op(ps, ps->s, '|') || (ps->open_groups && at_op(ps, ps->s, ')'));
}

static node_t *parse_alt(parser_t *ps);

/* '\' and what follows. */
static node_t *parse_escape(parser_t *ps)
{
    static const char asserts[] = "<>bB`'";
    static const char kinds[] = { WORD_START, WORD_END, WORD_EDGE, NOT_WORD_EDGE, TEXT_START, TEXT_END };
    int c = (unsigned char)ps->s[1];

    if (!c)
    {
        ps->error = REG_EESCAPE;
        return NULL;
    }

    ps->s += 2;

    if (c >= '1' && c <= '9')
    {
        if (!(ps->closed & 1u << (c - '0')))
        {
            ps->error = REG_ESUBREG;
            return NULL;
        }

        ps->p->has_backref = 1;
        return new_node(ps, BACKREF, c - '0');
    }

    if (strchr(asserts, c))
        return new_node(ps, ASSERT, kinds[strchr(asserts, c) - asserts]);

    if (strchr("wWsS", c))
    {
        set_t set;

        memset(set, 0, sizeof(set));
        add_class(set, tolower(c) == 'w' ? "word" : "space", tolower(c) == 'w' ? 4 : 5);
        return new_set(ps, set, isupper(c));
    }

    return new_node(ps, CHAR, c);
}

/* first: 1 at the start of a branch, 2 after the ^ there (which only matters to BRE), else 0. */
static node_t *parse_atom(parser_t *ps, int first)
{
    int c = (unsigned char)*ps->s;

    if (at_op(ps, ps->s, '('))
    {
        node_t *n = new_node(ps, GROUP, ++ps->p->groups);

        if (!n)
            return NULL;

        if (++ps->nesting > MAX_NESTING)
        {
            ps->error = REG_ESPACE;
            return NULL;
        }

        skip_op(ps);
        ps->open_groups++;
        n->child = parse_alt(ps);
        ps->open_groups--;
        ps->nesting--;

        if (ps->error)
            return NULL;

        if (!at_op(ps, ps->s, ')'))
        {
            ps->error = REG_EPAREN;
            return NULL;
        }

        skip_op(ps);
        n->groups = 1;

        if (n->x < 10)
            ps->closed |= 1u << n->x;

        return n;
    }

    if (!ps->extended && c == '\\' && ps->s[1] == ')')
    {
        ps->error = REG_EPAREN;
        return NULL;
    }

    /* A repetition with nothing to repeat: only BRE's * is a plain character then. */
    if (first && ((ps->extended && c && strchr("*+?{", c)) || (!ps->extended && c == '\\' && ps->s[1] == '{')))
    {
        ps->error = REG_BADRPT;
        return NULL;
    }

    if (c == '\\')
        return parse_escape(ps);

    ps->s++;

    if (c == '[')
        return parse_bracket(ps);

    if (c == '.')
        return new_node(ps, ANY, 0);

    if (c == '^' && (ps->extended || first == 1))
        return new_node(ps, ASSERT, LINE_START);

    if (c == '$' && (ps->extended || at_branch_end(ps)))
        return new_node(ps, ASSERT, LINE_END);

    return new_node(ps, CHAR, c);
}

/* "m}", "m,}", "m,n}" or ",n}" at s: returns what follows, or NULL if it is none. */
static const char *parse_counts(const parser_t *ps, const char *s, int *min, int *max)
{
    int value[2] = { -1, -1 }, comma = 0;

    for (; ; s++)
    {
        if (isdigit((unsigned char)*s))
        {
            int v = value[comma] < 0 ? 0 : value[comma];

            value[comma] = v > RE_DUP_MAX ? v : v * 10 + *s - '0';
        }
        else if (*s == ',' && !comma)
        {
            comma = 1;
        }
        else
        {
            break;
        }
    }

    if (!at_op(ps, s, '}') || (value[0] < 0 && !comma))
        return NULL;

    *min = value[0] < 0 ? 0 : value[0];
    *max = comma ? value[1] : value[0];
    return s + (ps->extended ? 1 : 2);
}

static node_t *parse_repeats(parser_t *ps, node_t *atom)
{
    while (atom)
    {
        int min = 0, max = -1;

        if (*ps->s == '*')
        {
            ps->s++;
        }
        else if (at_op(ps, ps->s, '+') || at_op(ps, ps->s, '?'))
        {
            if (at_op(ps, ps->s, '+'))
                min = 1;
            else
                max = 1;

            skip_op(ps);
        }
        else if (at_op(ps, ps->s, '{'))
        {
            const char *after = parse_counts(ps, ps->s + (ps->extended ? 1 : 2), &min, &max);

            if (!after)
            {
                if (ps->extended)
                    return atom;            /* a{x: the { is a plain character */

                ps->error = strstr(ps->s, "\\}") ? REG_BADBR : REG_EBRACE;
                return NULL;
            }

            if (min > RE_DUP_MAX || max > RE_DUP_MAX || (max >= 0 && max < min))
            {
                ps->error = max >= 0 && max < min ? REG_BADBR : REG_ESPACE;
                return NULL;
            }

            ps->s = after;
        }
        else
        {
            return atom;
        }

        node_t *n = new_node(ps, REPEAT, 0);

        if (!n)
            return NULL;

        n->child = atom;
        n->groups = atom->groups;
        n->min = min;
        n->max = max;
        atom = n;
    }

    return NULL;
}

static node_t *parse_branch(parser_t *ps)
{
    node_t *cat = new_node(ps, CAT, 0);
    node_t **last = cat ? &cat->child : NULL;
    int first = 1;

    while (cat && !at_branch_end(ps))
    {
        node_t *n = parse_atom(ps, first);

        /* In a basic expression \(* and ^* begin with a plain '*'. */
        int anchor = n && first && !ps->extended && n->op == ASSERT && n->x == LINE_START;

        if (!anchor && n)
            n = parse_repeats(ps, n);

        first = anchor ? 2 : 0;

        if (!n)
            return NULL;

        cat->groups |= n->groups;
        *last = n;
        last = &n->next;
    }

    return cat;
}

static node_t *parse_alt(parser_t *ps)
{
    node_t *branch = parse_branch(ps);

    if (!branch || !at_op(ps, ps->s, '|'))
        return branch;

    node_t *alt = new_node(ps, ALT, 0);

    if (!alt)
        return NULL;

    alt->child = branch;
    alt->groups = branch->groups;

    while (at_op(ps, ps->s, '|'))
    {
        skip_op(ps);
        branch->next = parse_branch(ps);
        branch = branch->next;

        if (!branch)
            return NULL;

        alt->groups |= branch->groups;
    }

    return alt;
}

/* ------------------------------------------------------------------ */
/* The program                                                         */
/* ------------------------------------------------------------------ */

/* Returns the place of the new instruction, or -1. */
static int emit(program_t *p, int op, int x, int y)
{
    if (p->len == p->room)
    {
        int room = p->room ? p->room * 2 : 32;
        inst_t *grown = room > 2 * MAX_PROGRAM ? NULL : realloc(p->prog, (size_t)room * sizeof(inst_t));

        if (!grown)
            return -1;

        p->prog = grown;
        p->room = room;
    }

    inst_t *i = &p->prog[p->len];

    i->op = op;
    i->x = x;
    i->y = y;
    return p->len < MAX_PROGRAM ? p->len++ : -1;
}

/*
 * Writes the program of n. That of a REPEAT is
 *     min times: child
 *     with a max, max - min times: SPLIT here,end  child
 *     without: L: SPLIT M,end  M: MARK  child  AGAIN L
 * (repeat_entry() counts on it). MARK and AGAIN stop backtrack() from going
 * round with nothing matched. A node written several times remembers the
 * last place; all are alike. Returns 0 if there is no room.
 */
static int generate(program_t *p, node_t *n)
{
    int ok = 1;

    n->start = p->len;

    switch (n->op)
    {
        case GROUP:
            ok = emit(p, SAVE, 2 * n->x, 0) >= 0 && generate(p, n->child) &&
                 emit(p, SAVE, 2 * n->x + 1, 0) >= 0;
            break;

        case CAT:
            for (node_t *c = n->child; c && ok; c = c->next)
                ok = generate(p, c);
            break;

        case ALT:
        {
            int jumps = -1;     /* the JUMPs to the end, linked by their targets */

            for (node_t *c = n->child; c && ok; c = c->next)
            {
                int split = c->next ? emit(p, SPLIT, p->len + 1, 0) : 0;

                ok = split >= 0 && generate(p, c);

                if (ok && c->next)
                {
                    int jump = emit(p, JUMP, jumps, 0);

                    ok = jump >= 0;
                    jumps = jump;
                    p->prog[split].y = p->len;
                }
            }

            while (ok && jumps >= 0)
            {
                int next = p->prog[jumps].x;

                p->prog[jumps].x = p->len;
                jumps = next;
            }
            break;
        }

        case REPEAT:
        {
            int first_split = 0, stride = 0;

            for (int i = 0; i < n->min && ok; i++)
                ok = generate(p, n->child);

            if (n->max < 0 && ok)
            {
                int split = emit(p, SPLIT, p->len + 1, 0);
                int loop = p->loops++;

                ok = split >= 0 && emit(p, MARK, loop, 0) >= 0 && generate(p, n->child) &&
                     emit(p, AGAIN, split, loop) >= 0;

                if (ok)
                    p->prog[split].y = p->len;
                break;
            }

            for (int i = n->min; i < n->max && ok; i++)
            {
                int split = emit(p, SPLIT, p->len + 1, 0);

                ok = split >= 0 && generate(p, n->child);

                if (i == n->min)
                {
                    first_split = split;
                    stride = p->len - split;
                }
            }

            for (int i = n->min; i < n->max && ok; i++)
                p->prog[first_split + (i - n->min) * stride].y = p->len;
            break;
        }

        default:
            ok = emit(p, n->op, n->x, 0) >= 0;
            break;
    }

    n->end = p->len;
    return ok;
}

/* Where the program of REPEAT n goes on after done times. */
static int repeat_entry(const node_t *n, int done)
{
    int child = n->child->end - n->child->start;

    if (done <= n->min)
        return n->start + done * child;

    if (n->max < 0)
        return n->start + n->min * child;

    return n->start + n->min * child + (done - n->min) * (child + 1);
}

/* What a match can begin with: everything reachable without reading. */
static void find_first(program_t *p)
{
    int top = 0;

    p->round++;
    p->stack[top++] = 0;
    p->seen[0] = p->round;

    while (top > 0)
    {
        int pc = p->stack[--top];
        const inst_t *i = &p->prog[pc];
        int to[2] = { -1, -1 };

        switch (i->op)
        {
            case CHAR:
                p->first[i->x] = 1;

                if (p->flags & REG_ICASE)
                    p->first[toupper(i->x)] = 1;
                break;
            case SET:
                for (int c = 0; c < 256; c++)
                    p->first[c] |= (unsigned char)set_has(p->sets[i->x], c);
                break;
            case ANY:
                memset(p->first, 1, sizeof(p->first));
                break;
            case MATCH:
            case BACKREF:
                p->can_be_empty = 1;
                break;
            case SPLIT:
                to[0] = i->x;
                to[1] = i->y;
                break;
            case JUMP:
            case AGAIN:
                to[0] = i->x;
                break;
            default:
                to[0] = pc + 1;
                break;
        }

        for (int k = 0; k < 2; k++)
        {
            if (to[k] >= 0 && p->seen[to[k]] != p->round)
            {
                p->seen[to[k]] = p->round;
                p->stack[top++] = to[k];
            }
        }
    }
}

static void free_program(program_t *p)
{
    while (p->nodes)
    {
        node_t *n = p->nodes;

        p->nodes = n->all;
        free(n);
    }

    free(p->prog);
    free(p->sets);
    free(p->now);
    free(p->after);
    free(p->seen);
    free(p->stack);
    free(p);
}

int regcomp(regex_t *re, const char *pattern, int flags)
{
    program_t *p = calloc(1, sizeof(*p));
    parser_t ps = { p, pattern, flags & REG_EXTENDED, 0, 0, 0, 0 };

    if (!p)
        return REG_ESPACE;

    p->flags = flags;
    p->tree = parse_alt(&ps);

    if (!ps.error && (!p->tree || *ps.s))
        ps.error = REG_EPAREN;

    /* Bytes are compared in lower case. */
    for (node_t *n = p->nodes; n && (flags & REG_ICASE); n = n->all)
    {
        if (n->op == CHAR)
            n->x = tolower(n->x);
    }

    if (!ps.error && (!generate(p, p->tree) || emit(p, MATCH, 0, 0) < 0))
        ps.error = REG_ESPACE;

    if (!ps.error)
    {
        size_t len = (size_t)p->len;

        p->now = malloc(len * sizeof(thread_t));
        p->after = malloc(len * sizeof(thread_t));
        p->seen = calloc(len, sizeof(int));
        p->stack = malloc(len * sizeof(int));

        if (!p->now || !p->after || !p->seen || !p->stack)
            ps.error = REG_ESPACE;
    }

    if (ps.error)
    {
        free_program(p);
        return ps.error;
    }

    find_first(p);
    p->anchored = p->prog[0].op == ASSERT &&
                  (p->prog[0].x == TEXT_START || (p->prog[0].x == LINE_START && !(flags & REG_NEWLINE)));

    re->re_nsub = (size_t)p->groups;
    re->re_program = p;
    return 0;
}

void regfree(regex_t *re)
{
    if (re->re_program)
        free_program(re->re_program);

    re->re_program = NULL;
}

/* ------------------------------------------------------------------ */
/* Matching                                                            */
/* ------------------------------------------------------------------ */

static int holds(const text_t *t, int assertion, regoff_t at)
{
    int newline = t->p->flags & REG_NEWLINE;
    int here = at < t->end && is_word(t->s[at]);

    /* With REG_NOTBOL and REG_STARTEND the text goes on to the left of begin. */
    int more = at > t->begin || (at > 0 && (t->flags & REG_NOTBOL) && (t->flags & REG_STARTEND));
    int before = more && is_word(t->s[at - 1]);

    switch (assertion)
    {
        case LINE_START:
            return (at == t->begin && !(t->flags & REG_NOTBOL)) || (newline && more && t->s[at - 1] == '\n');
        case LINE_END:
            return (at == t->end && !(t->flags & REG_NOTEOL)) || (newline && at < t->end && t->s[at] == '\n');
        case WORD_START:    return !before && here;
        case WORD_END:      return before && !here;
        case WORD_EDGE:     return before != here;
        case NOT_WORD_EDGE: return before == here;
        case TEXT_START:    return at == t->begin && !(t->flags & REG_NOTBOL);
        default:            return at == t->end && !(t->flags & REG_NOTEOL);
    }
}

/* Whether the byte c is one that i reads. */
static int reads(const program_t *p, const inst_t *i, int c)
{
    switch (i->op)
    {
        case CHAR: return (p->flags & REG_ICASE ? tolower(c) : c) == i->x;
        case SET:  return set_has(p->sets[i->x], c);
        case ANY:  return c != '\n' || !(p->flags & REG_NEWLINE);
        default:   return 0;
    }
}

/*
 * Adds pc, with all that can be reached from it without reading, to the
 * list of n threads (those at stop, too: they are at the end). Returns the
 * new n.
 */
static int add_thread(const text_t *t, thread_t *list, int n, int pc, int stop, regoff_t start, regoff_t at)
{
    program_t *p = t->p;
    int top = 0;

    p->stack[top++] = pc;

    while (top > 0)
    {
        pc = p->stack[--top];

        while (p->seen[pc] != p->round)
        {
            const inst_t *i = &p->prog[pc];

            p->seen[pc] = p->round;

            if (pc == stop || i->op == CHAR || i->op == SET || i->op == ANY || i->op == MATCH)
            {
                list[n].pc = pc;
                list[n++].start = start;
                break;
            }

            if (i->op == SPLIT)
            {
                if (p->seen[i->y] != p->round)
                    p->stack[top++] = i->y;

                pc = i->x;
            }
            else if (i->op == JUMP || i->op == AGAIN)
            {
                pc = i->x;
            }
            else if (i->op == ASSERT && !holds(t, i->x, at))
            {
                break;
            }
            else
            {
                pc++;
            }
        }
    }

    return n;
}

static void swap_lists(program_t *p)
{
    thread_t *list = p->now;

    p->now = p->after;
    p->after = list;
}

/* Finds the leftmost longest match. any: whether there is one is enough. */
static int search(const text_t *t, regmatch_t *match, int any)
{
    program_t *p = t->p;
    int stop = p->len - 1, n = 0, found = 0;

    p->round++;

    for (regoff_t at = t->begin; ; at++)
    {
        /* A match can begin here, unless there is one further left. */
        if (!found && (!p->anchored || at == t->begin))
        {
            if (n == 0 && !p->can_be_empty)
            {
                while (at < t->end && !p->first[t->s[at]] && !p->anchored)
                    at++;

                if (at == t->end)
                    return 0;

                p->round++;     /* what was seen, was seen further left */
            }

            n = add_thread(t, p->now, n, 0, stop, at, at);
        }

        if (n == 0 && (found || p->anchored))
            break;

        /* The threads are in the order of where they began. */
        for (int i = 0; i < n; i++)
        {
            if (p->now[i].pc == stop)
            {
                if (any)
                    return 1;

                match->rm_so = p->now[i].start;
                match->rm_eo = at;
                found = 1;

                while (n > i + 1 && p->now[n - 1].start > match->rm_so)
                    n--;
            }
        }

        if (at == t->end)
            break;

        int c = t->s[at], m = 0;

        p->round++;

        for (int i = 0; i < n; i++)
        {
            if (reads(p, &p->prog[p->now[i].pc], c) && (!found || p->now[i].start <= match->rm_so))
                m = add_thread(t, p->after, m, p->now[i].pc + 1, stop, p->now[i].start, at + 1);
        }

        swap_lists(p);
        n = m;
    }

    return found;
}

/*
 * Runs the program from pc to stop on the text from a. ends == NULL: returns
 * whether it can end at b exactly. Else sets ends[k - a] for each k <= b
 * where it can end.
 */
static int run_part(const text_t *t, int pc, int stop, regoff_t a, regoff_t b, char *ends)
{
    program_t *p = t->p;

    p->round++;

    int n = add_thread(t, p->now, 0, pc, stop, 0, a);

    for (regoff_t at = a; ; at++)
    {
        int ended = p->seen[stop] == p->round;

        if (ends)
            ends[at - a] = (char)ended;

        if (at == b)
            return ended;

        if (n == 0)
        {
            if (ends)
                memset(ends + (at - a), 0, (size_t)(b - at + 1));

            return 0;
        }

        int m = 0;

        p->round++;

        for (int i = 0; i < n; i++)
        {
            if (p->now[i].pc != stop && reads(p, &p->prog[p->now[i].pc], t->s[at]))
                m = add_thread(t, p->after, m, p->now[i].pc + 1, stop, 0, at + 1);
        }

        swap_lists(p);
        n = m;
    }
}

/*
 * The farthest k in from..b where n can end, so that the program from pc to
 * stop matches the rest, up to b. -1 if there is none, -2 without memory.
 */
static regoff_t longest_part(const text_t *t, const node_t *n, regoff_t a, regoff_t from, regoff_t b, int pc, int stop)
{
    char few[256], *ends = b - a < (regoff_t)sizeof(few) ? few : malloc((size_t)(b - a + 1));
    regoff_t k = b;

    if (!ends)
        return -2;

    run_part(t, n->start, n->end, a, b, ends);

    while (k >= from && !(ends[k - a] && run_part(t, pc, stop, k, b, NULL)))
        k--;

    if (ends != few)
        free(ends);

    return k >= from ? k : -1;
}

static void forget_groups(const text_t *t, const node_t *n)
{
    if (n->op == GROUP)
        t->groups[n->x].rm_so = t->groups[n->x].rm_eo = -1;

    if (n->op == GROUP || n->op == REPEAT)
    {
        forget_groups(t, n->child);
    }
    else if (n->op == CAT || n->op == ALT)
    {
        for (const node_t *c = n->child; c; c = c->next)
            if (c->groups)
                forget_groups(t, c);
    }
}

/* n is known to match a..b exactly: finds its groups. Returns 0 without memory. */
static int dissect(const text_t *t, const node_t *n, regoff_t a, regoff_t b)
{
    if (!n->groups)
        return 1;

    switch (n->op)
    {
        case GROUP:
            t->groups[n->x].rm_so = a;
            t->groups[n->x].rm_eo = b;
            return dissect(t, n->child, a, b);

        case ALT:
            for (const node_t *c = n->child; c; c = c->next)
            {
                if (run_part(t, c->start, c->end, a, b, NULL))
                    return dissect(t, c, a, b);
            }
            return 1;

        case CAT:
            for (const node_t *c = n->child; c; c = c->next)
            {
                regoff_t k = c->next ? longest_part(t, c, a, a, b, c->end, n->end) : b;

                if (k < 0 || !dissect(t, c, a, k))
                    return k == -1;

                a = k;
            }
            return 1;

        default:    /* REPEAT */
        {
            if (n->max == 0)
                return 1;

            if (a == b)
                return !run_part(t, n->child->start, n->child->end, a, a, NULL) || dissect(t, n->child, a, a);

            int done = 0;

            while (a < b)
            {
                regoff_t k = longest_part(t, n->child, a, a + 1, b, repeat_entry(n, ++done), n->end);

                /* The groups are those of the last time round. */
                forget_groups(t, n->child);

                if (k < 0 || !dissect(t, n->child, a, k))
                    return k == -1;

                a = k;
            }

            /* {2,} and the like: the rest of the times matched nothing. */
            return done >= n->min || dissect(t, n->child, b, b);
        }
    }
}

/*
 * Tries every way from pc on, keeping the longest match in t->best.
 * Returns 1 when it need not look further.
 */
static int backtrack(text_t *t, int pc, regoff_t at)
{
    const program_t *p = t->p;
    int done = 0;

    if (++t->depth > MAX_DEPTH)
    {
        t->too_deep = 1;
        t->depth--;
        return 1;
    }

    for (;;)
    {
        const inst_t *i = &p->prog[pc];

        if (i->op == CHAR || i->op == SET || i->op == ANY)
        {
            if (at == t->end || !reads(p, i, t->s[at]))
                break;

            at++;
            pc++;
        }
        else if (i->op == ASSERT)
        {
            if (!holds(t, i->x, at))
                break;

            pc++;
        }
        else if (i->op == BACKREF)
        {
            regoff_t from = t->slots[2 * i->x], len = t->slots[2 * i->x + 1] - from, k = 0;

            if (from < 0 || len < 0 || len > t->end - at)
                break;

            while (k < len && (p->flags & REG_ICASE ? tolower(t->s[from + k]) == tolower(t->s[at + k])
                                                    : t->s[from + k] == t->s[at + k]))
                k++;

            if (k < len)
                break;

            at += len;
            pc++;
        }
        else if (i->op == JUMP)
        {
            pc = i->x;
        }
        else if (i->op == AGAIN)
        {
            /* Once more, unless this time round matched nothing. */
            pc = t->marks[i->y] == at ? pc + 1 : i->x;
        }
        else if (i->op == SPLIT)
        {
            if (backtrack(t, i->x, at))
            {
                done = 1;
                break;
            }

            pc = i->y;
        }
        else if (i->op == SAVE || i->op == MARK)
        {
            regoff_t *slot = i->op == SAVE ? &t->slots[i->x] : &t->marks[i->x];
            regoff_t old = *slot, old_end = 0;
            int opens = i->op == SAVE && !(i->x & 1);

            *slot = at;

            if (opens)
            {
                old_end = slot[1];
                slot[1] = -1;       /* \1 inside its own group matches nothing */
            }

            done = backtrack(t, pc + 1, at);
            *slot = old;

            if (opens)
                slot[1] = old_end;
            break;
        }
        else    /* MATCH */
        {
            if (at > t->best[1])
            {
                t->slots[1] = at;
                memcpy(t->best, t->slots, (size_t)(2 * p->groups + 2) * sizeof(regoff_t));
            }

            done = at == t->end;
            break;
        }
    }

    t->depth--;
    return done;
}

static int search_backtracking(text_t *t, regmatch_t *groups)
{
    program_t *p = t->p;
    size_t slots = (size_t)(2 * p->groups + 2);

    t->slots = malloc((2 * slots + (size_t)p->loops) * sizeof(regoff_t));

    if (!t->slots)
        return REG_ESPACE;

    t->best = t->slots + slots;
    t->marks = t->best + slots;
    t->best[1] = -1;

    for (regoff_t at = t->begin; at <= t->end && t->best[1] < 0 && !t->too_deep; at++)
    {
        if (p->anchored && at > t->begin)
            break;

        if (!p->can_be_empty && (at == t->end || !p->first[t->s[at]]))
            continue;

        for (size_t i = 0; i < slots; i++)
            t->slots[i] = -1;
        for (int i = 0; i < p->loops; i++)
            t->marks[i] = -1;

        t->slots[0] = at;
        backtrack(t, 0, at);
    }

    int found = t->best[1] >= 0;

    for (int i = 0; found && i <= p->groups; i++)
    {
        groups[i].rm_so = t->best[2 * i + 1] < 0 ? -1 : t->best[2 * i];
        groups[i].rm_eo = t->best[2 * i + 1];
    }

    free(t->slots);
    return t->too_deep ? REG_ESPACE : found ? 0 : REG_NOMATCH;
}

int regexec(const regex_t *re, const char *string, size_t nmatch, regmatch_t *pmatch, int flags)
{
    program_t *p = re->re_program;
    text_t t;
    regmatch_t few[10], *groups = few;
    int result;

    memset(&t, 0, sizeof(t));
    t.p = p;
    t.s = (const unsigned char *)string;
    t.flags = flags;
    t.begin = flags & REG_STARTEND ? pmatch[0].rm_so : 0;
    t.end = flags & REG_STARTEND ? pmatch[0].rm_eo : (regoff_t)strlen(string);

    if (p->flags & REG_NOSUB)
        nmatch = 0;

    /* The round numbers start again long before they could overflow. */
    if (p->round > 1 << 30)
    {
        memset(p->seen, 0, (size_t)p->len * sizeof(int));
        p->round = 0;
    }

    if (nmatch == 0 && !p->has_backref)
        return search(&t, few, 1) ? 0 : REG_NOMATCH;

    if (p->groups >= 10)
        groups = malloc((size_t)(p->groups + 1) * sizeof(*groups));

    if (!groups)
        return REG_ESPACE;

    for (int i = 0; i <= p->groups; i++)
        groups[i].rm_so = groups[i].rm_eo = -1;

    t.groups = groups;

    if (p->has_backref)
    {
        result = search_backtracking(&t, groups);
    }
    else
    {
        result = search(&t, groups, 0) ? 0 : REG_NOMATCH;

        if (!result && nmatch > 1 && !dissect(&t, p->tree, groups[0].rm_so, groups[0].rm_eo))
            result = REG_ESPACE;
    }

    for (size_t i = 0; !result && i < nmatch; i++)
    {
        if (i <= (size_t)p->groups)
            pmatch[i] = groups[i];
        else
            pmatch[i].rm_so = pmatch[i].rm_eo = -1;
    }

    if (groups != few)
        free(groups);

    return result;
}

size_t regerror(int code, const regex_t *re, char *buf, size_t size)
{
    static const char *const messages[] =
    {
        "Success", "No match", "Invalid regular expression", "Invalid collation character",
        "Invalid character class name", "Trailing backslash", "Invalid back reference",
        "Unmatched [, [^, [:, [., or [=", "Unmatched ( or \\(", "Unmatched \\{",
        "Invalid content of \\{\\}", "Invalid range end", "Regular expression too big",
        "Invalid preceding regular expression",
    };
    const char *s = code >= 0 && code < (int)(sizeof(messages) / sizeof(messages[0])) ? messages[code] : "Unknown error";
    size_t len = strlen(s);

    (void)re;

    if (size > 0)
    {
        size_t n = len < size ? len : size - 1;

        memcpy(buf, s, n);
        buf[n] = '\0';
    }

    return len + 1;
}
