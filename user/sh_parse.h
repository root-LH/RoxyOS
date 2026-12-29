#ifndef USER_SH_PARSE_H
#define USER_SH_PARSE_H

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The shell's language: text -> tree. Reads one command at a time, asking
 * for more input lines as long as it is not complete (an open quote, "if"
 * without "fi", ...). sh_expand.h says what the words mean, sh.c runs the tree.
 */

/* ------------------------------------------------------------------ */
/* Memory that is given back all at once                               */
/* ------------------------------------------------------------------ */

typedef struct chunk
{
    struct chunk *next;         /* the one before */
    size_t used, size;
    long long data[];
} chunk_t;

typedef struct
{
    chunk_t *top;
} arena_t;

typedef struct
{
    chunk_t *top;
    size_t used;
} mark_t;

static void *xrealloc(void *p, size_t size)
{
    p = realloc(p, size);

    if (!p)
    {
        fprintf(stderr, "sh: out of memory\n");
        exit(2);
    }

    return p;
}

static void *arena_alloc(arena_t *a, size_t size)
{
    size = (size + 7) & ~(size_t)7;

    if (!a->top || a->top->size - a->top->used < size)
    {
        size_t room = size > 4000 ? size : 4000;
        chunk_t *c = xrealloc(NULL, sizeof(chunk_t) + room);

        c->next = a->top;
        c->used = 0;
        c->size = room;
        a->top = c;
    }

    void *p = (char *)a->top->data + a->top->used;

    a->top->used += size;
    return memset(p, 0, size);
}

static char *arena_copy(arena_t *a, const char *s, size_t len)
{
    char *p = arena_alloc(a, len + 1);

    memcpy(p, s, len);
    return p;
}

static mark_t arena_mark(const arena_t *a)
{
    return (mark_t){ a->top, a->top ? a->top->used : 0 };
}

/* Gives back what was allocated since the mark. */
static void arena_release(arena_t *a, mark_t m)
{
    while (a->top != m.top)
    {
        chunk_t *c = a->top;

        a->top = c->next;
        free(c);
    }

    if (a->top)
        a->top->used = m.used;
}

/* ------------------------------------------------------------------ */
/* The tree                                                            */
/* ------------------------------------------------------------------ */

typedef enum
{
    P_TEXT,
    P_VAR,          /* $name ${name} ${name:-word} ... */
    P_COMMAND,      /* $(...) `...` */
    P_ARITH,        /* $((...)) */
} part_kind_t;

typedef struct part
{
    struct part *next;
    part_kind_t kind;
    int quoted;             /* in quotes: not split, no file name pattern */
    char *text;             /* the text, or the variable's name */
    char op;                /* ${name op word}: one of - = ? + % #, l for ${#name}; 0 = none */
    char twice;             /* %% or ## */
    char colon;             /* :- := :? :+ */
    struct part *word;      /* after op; the expression of P_ARITH */
    struct node *body;      /* P_COMMAND */
} part_t;

typedef struct word
{
    struct word *next;
    char *name;             /* name=parts, before a command */
    part_t *parts;
} word_t;

typedef enum
{
    R_IN,           /* <  */
    R_OUT,          /* >  */
    R_APPEND,       /* >> */
    R_BOTH,         /* <> */
    R_COPY,         /* >& <& */
    R_HERE,         /* << */
} redir_kind_t;

typedef struct redir
{
    struct redir *next;
    redir_kind_t kind;
    int fd;
    word_t *target;         /* file, descriptor, or the text of << */
} redir_t;

typedef enum
{
    N_SIMPLE,       /* assigns words */
    N_PIPE,         /* the commands from a on */
    N_NOT,          /* ! a */
    N_AND,          /* a && b */
    N_OR,           /* a || b */
    N_LIST,         /* the commands from a on, one after the other */
    N_BACKGROUND,   /* a & */
    N_IF,           /* if a; then b; else c; fi */
    N_WHILE,        /* while a; do b; done */
    N_UNTIL,
    N_FOR,          /* for name in words; do b; done */
    N_CASE,         /* case words in: the N_ITEMs from a on */
    N_ITEM,         /* words (patterns) ) b ;; */
    N_GROUP,        /* { a; } */
    N_SUBSHELL,     /* ( a ) */
    N_FUNCTION,     /* name() a */
} node_kind_t;

typedef struct node
{
    struct node *next;      /* in a list, a pipeline or a case */
    node_kind_t kind;
    struct node *a, *b, *c;
    word_t *assigns, *words;
    char *name;
    int all_params;         /* N_FOR without "in" */
    redir_t *redirs;
} node_t;

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

typedef struct source
{
    const char *buf;                        /* what there is; may change with fill */
    size_t pos, len;
    int (*fill)(struct source *s);          /* gets the next line; 0 at the end. NULL: buf is all */
    int ended;
    int line;                               /* 0 = not worth mentioning */
    int fresh;                              /* nothing of the command has been read yet */
    int fd;                                 /* for sh.c's fill functions */
    char *own;
    size_t room;
} source_t;

static source_t *src;
static arena_t *tree;           /* where nodes go */
static jmp_buf *parse_failed;   /* longjmp here after a message */
static int parse_depth;
static int parse_cancelled;     /* the user gave up on the command (Ctrl+C): no message */

/* A here-document whose text begins after the end of this line */
typedef struct pending
{
    struct pending *next;
    redir_t *redir;
    char *end;
    int quoted, strip_tabs;
} pending_t;

static pending_t *pending;

static void syntax_error(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

static void syntax_error(const char *fmt, ...)
{
    va_list ap;

    if (parse_cancelled)
        longjmp(*parse_failed, 1);

    fflush(stdout);
    fprintf(stderr, "sh: ");

    if (src->line)
        fprintf(stderr, "line %d: ", src->line);

    fprintf(stderr, "syntax error: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    longjmp(*parse_failed, 1);
}

/* The next character, -1 at the end of the input */
static int peek(void)
{
    while (src->pos >= src->len)
    {
        if (src->ended || !src->fill || !src->fill(src))
        {
            src->ended = 1;
            return -1;
        }
    }

    src->fresh = 0;
    return (unsigned char)src->buf[src->pos];
}

/* The one n further on, 0 if that is not in the same line */
static int ahead(size_t n)
{
    return src->pos + n < src->len ? (unsigned char)src->buf[src->pos + n] : 0;
}

static int get(void)
{
    int c = peek();

    if (c >= 0)
        src->pos++;

    if (c == '\n' && src->line)
        src->line++;

    return c;
}

static int is_blank(int c)
{
    return c == ' ' || c == '\t';
}

static int is_name_start(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_name_char(int c)
{
    return is_name_start(c) || (c >= '0' && c <= '9');
}

/* Whether s[0..len) can be a variable's name */
static int is_name(const char *s, size_t len)
{
    if (len == 0 || !is_name_start((unsigned char)*s))
        return 0;

    while (len > 0 && is_name_char((unsigned char)*s))
        s++, len--;

    return len == 0;
}

/* ------------------------------------------------------------------ */
/* Words                                                               */
/* ------------------------------------------------------------------ */

typedef struct
{
    part_t *first, *last;
    size_t len, room;           /* of last->text, if it is text */
} parts_t;

static part_t *add_part(parts_t *b, part_kind_t kind, int quoted)
{
    part_t *p = arena_alloc(tree, sizeof(*p));

    p->kind = kind;
    p->quoted = quoted;

    if (b->last)
        b->last->next = p;
    else
        b->first = p;

    b->last = p;
    b->len = b->room = 0;
    return p;
}

static void add_char(parts_t *b, int c, int quoted)
{
    if (!b->last || b->last->kind != P_TEXT || b->last->quoted != quoted)
        add_part(b, P_TEXT, quoted);

    if (b->len + 1 >= b->room)
    {
        char *text = arena_alloc(tree, b->room ? 2 * b->room : 16);

        if (b->len)
            memcpy(text, b->last->text, b->len);

        b->room = b->room ? 2 * b->room : 16;
        b->last->text = text;
    }

    b->last->text[b->len++] = (char)c;
}

/* An empty quoted text: '' is a word, nothing is none. */
static void add_empty(parts_t *b)
{
    if (!b->last || b->last->kind != P_TEXT || !b->last->quoted)
        add_part(b, P_TEXT, 1)->text = arena_copy(tree, "", 0);
}

static node_t *parse_until_paren(void);
static node_t *parse_text(const char *text, size_t len);
static void read_dollar(parts_t *b, int quoted);
static void read_backquote(parts_t *b, int quoted);
static void read_double(parts_t *b);

static void read_single(parts_t *b)
{
    int c;

    get();
    add_empty(b);

    while ((c = get()) != '\'')
    {
        if (c < 0)
            syntax_error("missing closing '");

        add_char(b, c, 1);
    }
}

/* After ${name op: the word up to the } */
static part_t *read_brace_word(int quoted)
{
    parts_t b = { 0 };

    for (;;)
    {
        int c = peek();

        if (c < 0)
            syntax_error("missing closing }");
        else if (c == '}')
            break;
        else if (c == '\'' && !quoted)
            read_single(&b);
        else if (c == '"')
            read_double(&b);
        else if (c == '$')
            read_dollar(&b, quoted);
        else if (c == '`')
            read_backquote(&b, quoted);
        else if (c == '\\')
        {
            get();
            c = get();

            if (c == '\n')
                continue;
            if (quoted && c != '$' && c != '`' && c != '"' && c != '\\' && c != '}')
                add_char(&b, '\\', 1);
            if (c >= 0)
                add_char(&b, c, 1);
        }
        else
            add_char(&b, get(), quoted);
    }

    get();
    return b.first;
}

static int is_special_param(int c)
{
    return c > 0 && strchr("?$!#@*-", c) != NULL;
}

/* At the name after $ or ${: copies it. NULL if there is none */
static char *read_name(int braced)
{
    size_t n = 0;
    int c = peek();

    if (is_name_start(c))
    {
        while (is_name_char(ahead(n)))
            n++;
    }
    else if (c >= '0' && c <= '9')
    {
        for (n = 1; braced && ahead(n) >= '0' && ahead(n) <= '9'; n++)
            ;
    }
    else if (is_special_param(c))
        n = 1;
    else
        return NULL;

    char *name = arena_copy(tree, src->buf + src->pos, n);

    src->pos += n;
    return name;
}

static void read_braced(parts_t *b, int quoted)
{
    part_t *p = add_part(b, P_VAR, quoted);
    int c = peek();

    /* ${#name} is a length, ${#} and ${#-word} are about $#. */
    if (c == '#' && (is_name_char(ahead(1)) || (is_special_param(ahead(1)) && ahead(2) == '}')))
    {
        get();
        p->op = 'l';
    }

    p->text = read_name(1);

    if (!p->text)
        syntax_error("bad ${...}");

    c = get();

    if (c == '}')
        return;

    if (c == ':')
    {
        p->colon = 1;
        c = get();
    }

    if (p->op || c <= 0 || !strchr(p->colon ? "-=?+" : "-=?+%#", c))
        syntax_error("bad ${...}");

    p->op = (char)c;

    if ((c == '%' || c == '#') && peek() == c)
    {
        get();
        p->twice = 1;
    }

    /* A pattern is one in double quotes too. */
    p->word = read_brace_word(c == '%' || c == '#' ? 0 : quoted);
}

/* After $((: the expression up to the )), where variables and commands are replaced first */
static part_t *read_arith(void)
{
    parts_t b = { 0 };
    int depth = 0;

    for (;;)
    {
        int c = peek();

        if (c < 0)
            syntax_error("missing closing ))");
        else if (c == '$')
            read_dollar(&b, 1);
        else if (c == '`')
            read_backquote(&b, 1);
        else if (c == ')' && depth == 0)
        {
            get();

            if (get() != ')')
                syntax_error("missing closing ))");

            return b.first;
        }
        else
        {
            depth += (c == '(') - (c == ')');
            get();

            if (c != '"')
                add_char(&b, c, 1);
        }
    }
}

/* At a $: what it stands for, or the $ itself */
static void read_dollar(parts_t *b, int quoted)
{
    get();

    int c = peek();

    if (c == '(' && ahead(1) == '(')
    {
        src->pos += 2;

        part_t *expression = read_arith();

        add_part(b, P_ARITH, quoted)->word = expression;
    }
    else if (c == '(')
    {
        get();

        node_t *body = parse_until_paren();

        add_part(b, P_COMMAND, quoted)->body = body;
    }
    else if (c == '{')
    {
        get();
        read_braced(b, quoted);
    }
    else
    {
        char *name = read_name(0);

        if (name)
            add_part(b, P_VAR, quoted)->text = name;
        else
            add_char(b, '$', quoted);
    }
}

static void read_backquote(parts_t *b, int quoted)
{
    parts_t text = { 0 };
    int c;

    get();

    while ((c = get()) != '`')
    {
        if (c < 0)
            syntax_error("missing closing `");

        if (c == '\\' && (peek() == '`' || peek() == '\\' || peek() == '$' || (quoted && peek() == '"')))
            c = get();

        add_char(&text, c, 1);
    }

    node_t *body = text.first ? parse_text(text.first->text, text.len) : NULL;

    add_part(b, P_COMMAND, quoted)->body = body;
}

/*
 * Text as in double quotes, up to the character end (-1: the end of the
 * input, for a here-document, where " is nothing special)
 */
static void read_quoted_text(parts_t *b, int end)
{
    int c;

    while ((c = peek()) != end)
    {
        if (c < 0)
            syntax_error("missing closing \"");
        else if (c == '$')
            read_dollar(b, 1);
        else if (c == '`')
            read_backquote(b, 1);
        else if (c == '\\')
        {
            get();
            c = peek();

            if (c == '\n')
                get();
            else if (c == '$' || c == '`' || c == '\\' || (c >= 0 && c == end))
                add_char(b, get(), 1);
            else
                add_char(b, '\\', 1);
        }
        else
            add_char(b, get(), 1);
    }
}

static void read_double(parts_t *b)
{
    get();

    if (peek() == '"')
        add_empty(b);

    read_quoted_text(b, '"');
    get();
}

static int ends_word(int c)
{
    return c < 0 || is_blank(c) || strchr("\n;&|<>()", c) != NULL;
}

static word_t *read_word(void)
{
    parts_t b = { 0 };
    int c;

    while (!ends_word(c = peek()))
    {
        if (c == '\'')
            read_single(&b);
        else if (c == '"')
            read_double(&b);
        else if (c == '$')
            read_dollar(&b, 0);
        else if (c == '`')
            read_backquote(&b, 0);
        else if (c == '\\')
        {
            get();
            c = get();

            if (c < 0)
                add_char(&b, '\\', 1);
            else if (c != '\n')
                add_char(&b, c, 1);
        }
        else
            add_char(&b, get(), 0);
    }

    word_t *w = arena_alloc(tree, sizeof(*w));

    w->parts = b.first;
    return w;
}

/* ------------------------------------------------------------------ */
/* Tokens                                                              */
/* ------------------------------------------------------------------ */

typedef enum
{
    T_WORD,
    T_REDIR,        /* kind and fd in the token */
    T_NEWLINE,
    T_END,
    T_SEMI,         /* ;  */
    T_ITEM_END,     /* ;; */
    T_AMP,          /* &  */
    T_AND,          /* && */
    T_PIPE,         /* |  */
    T_OR,           /* || */
    T_OPEN,         /* (  */
    T_CLOSE,        /* )  */
} token_kind_t;

typedef struct
{
    token_kind_t kind;
    int ready;                  /* read, but not used */
    word_t *word;
    redir_kind_t redir;
    int fd;
    int strip_tabs;             /* <<- */
} token_t;

static token_t token;

/* The text of here-documents, which begins on the line after their << */
static void read_here_documents(void)
{
    while (pending)
    {
        pending_t *h = pending;
        parts_t text = { 0 };
        size_t end_len = strlen(h->end);

        for (;;)
        {
            parts_t line = { 0 };
            int c;

            /* The end of the input ends it too. */
            if (peek() < 0)
            {
                if (parse_cancelled)
                    syntax_error("cancelled");

                break;
            }

            while (h->strip_tabs && peek() == '\t')
                get();

            while ((c = get()) >= 0 && c != '\n')
                add_char(&line, c, 1);

            if (line.len == end_len && (!end_len || memcmp(line.first->text, h->end, end_len) == 0))
                break;

            for (size_t i = 0; i < line.len; i++)
                add_char(&text, line.first->text[i], 1);

            add_char(&text, '\n', 1);
        }

        pending = h->next;

        if (!h->quoted && text.first)
        {
            /* $ and ` count in it: reads it again, as if in double quotes. */
            source_t inner = { .buf = text.first->text, .len = text.len, .line = src->line }, *outer = src;
            pending_t *others = pending;
            parts_t parts = { 0 };

            pending = NULL;
            src = &inner;
            read_quoted_text(&parts, -1);
            src = outer;
            pending = others;
            text = parts;
        }

        h->redir->target->parts = text.first;
    }
}

static token_kind_t operator_token(int c)
{
    int doubled = ahead(0) == c;

    switch (c)
    {
        case ';': return doubled ? T_ITEM_END : T_SEMI;
        case '&': return doubled ? T_AND : T_AMP;
        case '|': return doubled ? T_OR : T_PIPE;
        case '(': return T_OPEN;
        default:  return T_CLOSE;
    }
}

static void read_redirection(void)
{
    int c = get(), next = ahead(0);

    token.kind = T_REDIR;
    token.strip_tabs = 0;

    if (token.fd < 0)
        token.fd = c == '<' ? 0 : 1;

    if (next == '&')
        token.redir = R_COPY;
    else if (c == '<' && next == '<')
    {
        token.redir = R_HERE;

        if (ahead(1) == '-')
        {
            token.strip_tabs = 1;
            get();
        }
    }
    else if (c == '<' && next == '>')
        token.redir = R_BOTH;
    else if (c == '>' && next == '>')
        token.redir = R_APPEND;
    else
    {
        token.redir = c == '<' ? R_IN : R_OUT;

        /* >| is > here: files are always overwritten. */
        if (c == '>' && next == '|')
            get();

        return;
    }

    get();
}

static void read_token(void)
{
    int c;

    token.ready = 1;

    while ((c = peek()) >= 0)
    {
        if (is_blank(c))
            get();
        else if (c == '\\' && ahead(1) == '\n')
            get(), get();
        else if (c == '#')
        {
            while ((c = peek()) >= 0 && c != '\n')
                get();
        }
        else
            break;
    }

    if (c < 0 || c == '\n')
    {
        get();
        token.kind = c < 0 ? T_END : T_NEWLINE;
        read_here_documents();
        return;
    }

    /* 2> : a number right before the redirection */
    size_t digits = 0;

    while (ahead(digits) >= '0' && ahead(digits) <= '9')
        digits++;

    token.fd = -1;

    if (digits == 1 && (ahead(digits) == '<' || ahead(digits) == '>'))
    {
        token.fd = atoi(src->buf + src->pos);
        src->pos += digits;
        c = peek();
    }

    if (c == '<' || c == '>')
        read_redirection();
    else if (ends_word(c))
    {
        get();
        token.kind = operator_token(c);

        if (token.kind == T_ITEM_END || token.kind == T_AND || token.kind == T_OR)
            get();
    }
    else
    {
        token.kind = T_WORD;
        word_t *w = read_word();

        token.word = w;
    }
}

static token_kind_t peek_token(void)
{
    if (!token.ready)
        read_token();

    return token.kind;
}

static void take_token(void)
{
    token.ready = 0;
}

/* The word if it is plain unquoted text, else "" */
static const char *plain(const word_t *w)
{
    const part_t *p = w->parts;

    return p && !p->next && p->kind == P_TEXT && !p->quoted ? p->text : "";
}

static void unexpected(void) __attribute__((noreturn));

static void unexpected(void)
{
    static const char *const names[] =
    {
        [T_WORD] = "word", [T_REDIR] = "redirection", [T_NEWLINE] = "end of line", [T_END] = "end of input",
        [T_SEMI] = "';'", [T_ITEM_END] = "';;'", [T_AMP] = "'&'", [T_AND] = "'&&'", [T_PIPE] = "'|'",
        [T_OR] = "'||'", [T_OPEN] = "'('", [T_CLOSE] = "')'",
    };

    /* The end of the line has been read: it is about the line before. */
    if (token.kind == T_NEWLINE && src->line > 1)
        src->line--;

    if (token.kind == T_WORD && *plain(token.word))
        syntax_error("unexpected '%s'", plain(token.word));

    syntax_error("unexpected %s", names[token.kind]);
}

static int at_word(const char *text)
{
    return peek_token() == T_WORD && strcmp(plain(token.word), text) == 0;
}

static void expect_word(const char *text)
{
    if (!at_word(text))
        unexpected();

    take_token();
}

static void skip_newlines(void)
{
    while (peek_token() == T_NEWLINE)
        take_token();
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static node_t *new_node(node_kind_t kind)
{
    node_t *n = arena_alloc(tree, sizeof(*n));

    n->kind = kind;
    return n;
}

static node_t *parse_list(void);
static node_t *parse_command(void);
static int at_list_end(void);

/* parse_list, but at least one command */
static node_t *parse_body(void)
{
    node_t *n = parse_list();

    if (!n)
        unexpected();

    return n;
}

static word_t *take_word(void)
{
    if (peek_token() != T_WORD)
        unexpected();

    take_token();
    return token.word;
}

/* The redirection at the token, and its file name. Returns where the next one goes. */
static redir_t **parse_redirection(redir_t **end)
{
    redir_t *r = arena_alloc(tree, sizeof(*r));
    int strip_tabs = token.strip_tabs;

    r->kind = token.redir;
    r->fd = token.fd;
    take_token();
    r->target = take_word();
    *end = r;

    if (r->kind == R_HERE)
    {
        pending_t *h = arena_alloc(tree, sizeof(*h)), **last = &pending;
        parts_t text = { 0 };

        h->redir = r;
        h->strip_tabs = strip_tabs;

        for (part_t *p = r->target->parts; p; p = p->next)
        {
            h->quoted |= p->quoted;

            if (p->kind != P_TEXT)
                syntax_error("the word after << must be plain text");

            for (const char *s = p->text; *s; s++)
                add_char(&text, *s, 1);
        }

        h->end = text.first ? text.first->text : "";

        while (*last)
            last = &(*last)->next;

        *last = h;
        r->target = arena_alloc(tree, sizeof(word_t));
    }

    return &r->next;
}

/* Whether w is name=... : then takes the name off. */
static int split_assignment(word_t *w)
{
    part_t *p = w->parts;
    char *eq = p && p->kind == P_TEXT && !p->quoted ? strchr(p->text, '=') : NULL;

    if (!eq || !is_name(p->text, (size_t)(eq - p->text)))
        return 0;

    w->name = arena_copy(tree, p->text, (size_t)(eq - p->text));
    p->text = eq + 1;

    if (!*p->text)
        w->parts = p->next;

    return 1;
}

static node_t *parse_simple(void)
{
    node_t *n = new_node(N_SIMPLE);
    word_t **assign = &n->assigns, **word = &n->words;
    redir_t **redir = &n->redirs;

    for (;;)
    {
        token_kind_t kind = peek_token();

        if (kind == T_REDIR)
            redir = parse_redirection(redir);
        else if (kind == T_WORD)
        {
            word_t *w = take_word();

            if (!n->words && split_assignment(w))
            {
                *assign = w;
                assign = &w->next;
            }
            else
            {
                *word = w;
                word = &w->next;
            }
        }
        else if (kind == T_OPEN && n->words && !n->words->next && !n->assigns && !n->redirs)
        {
            const char *name = plain(n->words);

            if (!is_name(name, strlen(name)))
                unexpected();

            take_token();

            if (peek_token() != T_CLOSE)
                unexpected();

            take_token();
            skip_newlines();

            node_t *f = new_node(N_FUNCTION);

            f->name = (char *)name;
            f->a = parse_command();

            if (f->a->kind < N_IF)
                syntax_error("the body of %s() must be in { }", name);

            return f;
        }
        else
            break;
    }

    if (!n->words && !n->assigns && !n->redirs)
        unexpected();

    return n;
}

/* After if or elif */
static node_t *parse_if(void)
{
    node_t *n = new_node(N_IF);

    n->a = parse_body();
    expect_word("then");
    n->b = parse_body();

    if (at_word("elif"))
    {
        take_token();
        n->c = parse_if();
        return n;
    }

    if (at_word("else"))
    {
        take_token();
        n->c = parse_body();
    }

    expect_word("fi");
    return n;
}

static node_t *parse_do(void)
{
    expect_word("do");

    node_t *n = parse_body();

    expect_word("done");
    return n;
}

static node_t *parse_for(void)
{
    node_t *n = new_node(N_FOR);
    word_t **word = &n->words;

    n->name = (char *)plain(take_word());

    if (!is_name(n->name, strlen(n->name)))
        syntax_error("bad variable name after for");

    n->all_params = 1;

    if (peek_token() == T_SEMI)
        take_token();

    skip_newlines();

    if (at_word("in"))
    {
        take_token();
        n->all_params = 0;

        while (peek_token() == T_WORD)
        {
            *word = take_word();
            word = &(*word)->next;
        }

        if (peek_token() != T_SEMI && peek_token() != T_NEWLINE)
            unexpected();

        take_token();
        skip_newlines();
    }

    n->b = parse_do();
    return n;
}

static node_t *parse_case(void)
{
    node_t *n = new_node(N_CASE), **item = &n->a;

    n->words = take_word();
    skip_newlines();
    expect_word("in");
    skip_newlines();

    while (!at_word("esac"))
    {
        node_t *i = *item = new_node(N_ITEM);
        word_t **pattern = &i->words;

        item = &i->next;

        if (peek_token() == T_OPEN)
            take_token();

        for (;;)
        {
            *pattern = take_word();
            pattern = &(*pattern)->next;

            if (peek_token() != T_PIPE)
                break;

            take_token();
        }

        if (peek_token() != T_CLOSE)
            unexpected();

        take_token();
        i->b = parse_list();

        /* The last one can do without ;; */
        if (peek_token() != T_ITEM_END)
            break;

        take_token();
        skip_newlines();
    }

    expect_word("esac");
    return n;
}

static node_t *parse_command(void)
{
    static const char *const starts[] = { "if", "while", "until", "for", "case", "{" };
    unsigned int k = 0;
    node_t *n;

    if (++parse_depth > 200)
        syntax_error("nested too deeply");

    if (peek_token() == T_OPEN)
    {
        take_token();
        n = new_node(N_SUBSHELL);
        n->a = parse_body();

        if (peek_token() != T_CLOSE)
            unexpected();

        take_token();
    }
    else
    {
        while (k < sizeof(starts) / sizeof(starts[0]) && !at_word(starts[k]))
            k++;

        if (k == sizeof(starts) / sizeof(starts[0]))
        {
            /* "| done": a word that ends something is not a command. */
            if (at_list_end())
                unexpected();

            parse_depth--;
            return parse_simple();
        }

        take_token();

        switch (k)
        {
            case 0:  n = parse_if(); break;
            case 3:  n = parse_for(); break;
            case 4:  n = parse_case(); break;
            case 5:
                n = new_node(N_GROUP);
                n->a = parse_body();
                expect_word("}");
                break;
            default:
                n = new_node(k == 1 ? N_WHILE : N_UNTIL);
                n->a = parse_body();
                n->b = parse_do();
                break;
        }
    }

    for (redir_t **redir = &n->redirs; peek_token() == T_REDIR; )
        redir = parse_redirection(redir);

    parse_depth--;
    return n;
}

static node_t *parse_pipeline(void)
{
    if (at_word("!"))
    {
        node_t *n = new_node(N_NOT);

        take_token();
        n->a = parse_pipeline();
        return n;
    }

    node_t *first = parse_command(), *last = first;

    if (peek_token() != T_PIPE)
        return first;

    while (peek_token() == T_PIPE)
    {
        take_token();
        skip_newlines();
        last = last->next = parse_command();
    }

    node_t *n = new_node(N_PIPE);

    n->a = first;
    return n;
}

static node_t *parse_and_or(void)
{
    node_t *left = parse_pipeline();

    while (peek_token() == T_AND || peek_token() == T_OR)
    {
        node_t *n = new_node(peek_token() == T_AND ? N_AND : N_OR);

        take_token();
        skip_newlines();
        n->a = left;
        n->b = parse_pipeline();
        left = n;
    }

    return left;
}

/* Whether the token ends a list: whatever began it knows if that is right. */
static int at_list_end(void)
{
    static const char *const ends[] = { "then", "elif", "else", "fi", "do", "done", "esac", "}" };

    switch (peek_token())
    {
        case T_END:
        case T_CLOSE:
        case T_ITEM_END:
            return 1;

        case T_WORD:
            for (unsigned int i = 0; i < sizeof(ends) / sizeof(ends[0]); i++)
            {
                if (at_word(ends[i]))
                    return 1;
            }

        /* fall through */
        default:
            return 0;
    }
}

/* Commands with ; & or, unless one_line, newlines between them. NULL if there are none */
static node_t *parse_commands(int one_line)
{
    node_t *list = new_node(N_LIST), **end = &list->a;

    for (;;)
    {
        if (!one_line)
            skip_newlines();

        if (at_list_end() || (one_line && peek_token() == T_NEWLINE))
            break;

        node_t *n = parse_and_or();
        token_kind_t kind = peek_token();

        if (kind == T_AMP)
        {
            node_t *bg = new_node(N_BACKGROUND);

            bg->a = n;
            n = bg;
        }

        *end = n;
        end = &n->next;

        if (kind == T_AMP || kind == T_SEMI)
            take_token();
        else if (kind != T_NEWLINE)
            break;
    }

    return list->a && !list->a->next ? list->a : list->a ? list : NULL;
}

static node_t *parse_list(void)
{
    return parse_commands(0);
}

/* The commands of $( up to the ): inside a word, so inside a token */
static node_t *parse_until_paren(void)
{
    token_t outer_token = token;

    token.ready = 0;

    if (++parse_depth > 200)
        syntax_error("nested too deeply");

    node_t *n = parse_list();

    if (peek_token() != T_CLOSE)
        unexpected();

    token = outer_token;
    parse_depth--;
    return n;
}

/* The commands in a text that has been read already (`...`) */
static node_t *parse_text(const char *text, size_t len)
{
    source_t inner = { .buf = text, .len = len, .line = src->line }, *outer = src;
    pending_t *others = pending;
    token_t outer_token = token;

    token.ready = 0;

    if (++parse_depth > 200)
        syntax_error("nested too deeply");

    pending = NULL;
    src = &inner;

    node_t *n = parse_list();

    if (peek_token() != T_END)
        unexpected();

    token = outer_token;
    src = outer;
    pending = others;
    parse_depth--;
    return n;
}

/*
 * Reads the next line of input with all that belongs to it, from s to a.
 * Returns 1 with the commands in *out (NULL: an empty line), 0 at the end
 * of the input, -1 after a message.
 */
static int parse_next(source_t *s, arena_t *a, node_t **out)
{
    source_t *outer_src = src;
    arena_t *outer_tree = tree;
    jmp_buf *outer_failed = parse_failed;
    jmp_buf here;
    volatile int result = 1;

    src = s;
    tree = a;
    parse_failed = &here;
    parse_depth = 0;
    pending = NULL;
    token.ready = 0;
    s->fresh = 1;
    parse_cancelled = 0;
    *out = NULL;

    if (setjmp(here) == 0)
    {
        *out = parse_commands(1);

        if (peek_token() != T_NEWLINE && token.kind != T_END)
            unexpected();

        result = token.kind == T_END && !*out ? 0 : 1;
    }
    else
        result = -1;

    token.ready = 0;
    pending = NULL;
    src = outer_src;
    tree = outer_tree;
    parse_failed = outer_failed;
    return result;
}

#endif
