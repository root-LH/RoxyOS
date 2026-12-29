#ifndef USER_AWK_PARSE_H
#define USER_AWK_PARSE_H

#include "awk_value.h"

/* awk's language: program text -> tree. */

/* ------------------------------------------------------------------ */
/* The tree                                                            */
/* ------------------------------------------------------------------ */

typedef enum
{
    /* Expressions */
    N_CONST,        /* value */
    N_REGEX,        /* regex; by itself: $0 ~ regex */
    N_GLOBAL,       /* global */
    N_LOCAL,        /* index: which parameter */
    N_FIELD,        /* $a */
    N_INDEX,        /* a[b, ...] */
    N_ASSIGN,       /* a = b */
    N_ASSIGN_OP,    /* a op= b */
    N_COND,         /* a ? b : c */
    N_OR, N_AND, N_NOT,
    N_IN,           /* (a, ...) in b */
    N_MATCH,        /* a ~ b; op '!' for !~ */
    N_COMPARE,      /* a op b, op: a token */
    N_CONCAT,       /* a b */
    N_ARITH,        /* a op b */
    N_NEGATE, N_PLUS,
    N_BEFORE,       /* ++a, op '+' or '-' */
    N_AFTER,        /* a++ */
    N_CALL,         /* function(a, ...) */
    N_BUILTIN,      /* op: which one; (a, ...) */
    N_GETLINE,      /* getline a < b; op: 0, '<' or '|' */
    N_GROUP,        /* (a, ...) : only in print and before in */
    /* Statements */
    N_EXPR,         /* a */
    N_PRINT,        /* print a, ... > b; op: 0, '>', T_APPEND or '|' */
    N_PRINTF,
    N_IF,           /* if (a) b else c */
    N_WHILE,        /* while (a) b */
    N_DO,           /* do b while (a) */
    N_FOR,          /* for (d; a; c) b */
    N_FOR_IN,       /* for (a in c) b */
    N_BLOCK,        /* { a } */
    N_NEXT, N_NEXTFILE, N_BREAK, N_CONTINUE,
    N_EXIT,         /* exit a */
    N_RETURN,       /* return a */
    N_DELETE,       /* delete a[b, ...], delete a */
} node_kind_t;

typedef struct node
{
    struct node *next;          /* in a list */
    struct node *a, *b, *c, *d;
    node_kind_t kind;
    int op, index, line;
    value_t value;
    awk_regex_t *regex;
    struct global *global;
    struct function *function;
} node_t;

/* A variable: a value or an array, which shows when it is first used */
typedef struct cell
{
    enum { C_UNSET, C_VALUE, C_ARRAY, C_REF } kind;
    int owned;                  /* the array goes with the cell */
    value_t value;
    array_t *array;
    struct cell *ref;           /* C_REF: a parameter that may turn out to be the caller's array */
} cell_t;

typedef enum { S_NONE, S_NF, S_FS } special_t;

typedef struct global
{
    struct global *next;
    special_t special;          /* something happens when it is set */
    cell_t cell;
    char name[];
} global_t;

typedef struct function
{
    struct function *next;
    char **params;
    int param_count;
    int defined, line;
    node_t *body;
    char name[];
} function_t;

typedef struct rule
{
    struct rule *next;
    node_t *from, *to;          /* pattern; pattern, pattern */
    node_t *body;               /* NULL: print */
    int no_body, inside;        /* inside: between from and to */
} rule_t;

static rule_t *begin_rules, *main_rules, *end_rules;
static global_t *globals[64];
static function_t *functions;

static global_t *find_global(const char *name)
{
    global_t **g = &globals[hash_text(name, strlen(name)) % 64];

    while (*g && strcmp((*g)->name, name) != 0)
        g = &(*g)->next;

    if (!*g)
    {
        *g = xrealloc(NULL, sizeof(global_t) + strlen(name) + 1);
        memset(*g, 0, sizeof(global_t));
        strcpy((*g)->name, name);
    }

    return *g;
}

static function_t *find_function(const char *name)
{
    function_t **f = &functions;

    while (*f && strcmp((*f)->name, name) != 0)
        f = &(*f)->next;

    if (!*f)
    {
        *f = xrealloc(NULL, sizeof(function_t) + strlen(name) + 1);
        memset(*f, 0, sizeof(function_t));
        strcpy((*f)->name, name);
    }

    return *f;
}

/* ------------------------------------------------------------------ */
/* Tokens                                                              */
/* ------------------------------------------------------------------ */

/* One-character tokens are that character. */
enum
{
    T_END = 256, T_NUMBER, T_STRING, T_NAME, T_CALL /* name( */, T_BUILTIN,
    T_AND, T_OR, T_NO_MATCH, T_LE, T_GE, T_EQ, T_NE, T_INC, T_DEC, T_APPEND,
    T_ADD_SET, T_SUB_SET, T_MUL_SET, T_DIV_SET, T_MOD_SET, T_POW_SET,
    /* Words, in the order of words[] */
    T_BEGIN, T_LAST /* END */, T_BREAK, T_CONTINUE, T_DELETE, T_DO, T_ELSE, T_EXIT, T_FOR, T_FUNC, T_FUNCTION,
    T_GETLINE, T_IF, T_IN, T_NEXT, T_NEXTFILE, T_PRINT, T_PRINTF, T_RETURN, T_WHILE,
};

static const char *const words[] =
{
    "BEGIN", "END", "break", "continue", "delete", "do", "else", "exit", "for", "func", "function",
    "getline", "if", "in", "next", "nextfile", "print", "printf", "return", "while",
};

typedef enum
{
    B_LENGTH, B_SUBSTR, B_INDEX, B_SPLIT, B_SUB, B_GSUB, B_GENSUB, B_MATCH, B_SPRINTF, B_TOLOWER, B_TOUPPER,
    B_SIN, B_COS, B_ATAN2, B_EXP, B_LOG, B_SQRT, B_INT, B_RAND, B_SRAND, B_SYSTEM, B_CLOSE, B_FFLUSH,
    B_SYSTIME, B_STRFTIME, B_MKTIME, B_STRTONUM, B_AND, B_OR, B_XOR, B_COMPL, B_LSHIFT, B_RSHIFT,
} builtin_id_t;

static const struct { const char *name; int least, most; } builtins[] =
{
    [B_LENGTH] = { "length", 0, 1 }, [B_SUBSTR] = { "substr", 2, 3 }, [B_INDEX] = { "index", 2, 2 },
    [B_SPLIT] = { "split", 2, 3 }, [B_SUB] = { "sub", 2, 3 }, [B_GSUB] = { "gsub", 2, 3 },
    [B_GENSUB] = { "gensub", 3, 4 }, [B_MATCH] = { "match", 2, 3 }, [B_SPRINTF] = { "sprintf", 1, INT_MAX },
    [B_TOLOWER] = { "tolower", 1, 1 }, [B_TOUPPER] = { "toupper", 1, 1 }, [B_SIN] = { "sin", 1, 1 },
    [B_COS] = { "cos", 1, 1 }, [B_ATAN2] = { "atan2", 2, 2 }, [B_EXP] = { "exp", 1, 1 }, [B_LOG] = { "log", 1, 1 },
    [B_SQRT] = { "sqrt", 1, 1 }, [B_INT] = { "int", 1, 1 }, [B_RAND] = { "rand", 0, 0 },
    [B_SRAND] = { "srand", 0, 1 }, [B_SYSTEM] = { "system", 1, 1 }, [B_CLOSE] = { "close", 1, 1 },
    [B_FFLUSH] = { "fflush", 0, 1 }, [B_SYSTIME] = { "systime", 0, 0 }, [B_STRFTIME] = { "strftime", 0, 2 },
    [B_MKTIME] = { "mktime", 1, 1 }, [B_STRTONUM] = { "strtonum", 1, 1 }, [B_AND] = { "and", 2, 2 },
    [B_OR] = { "or", 2, 2 }, [B_XOR] = { "xor", 2, 2 }, [B_COMPL] = { "compl", 1, 1 },
    [B_LSHIFT] = { "lshift", 2, 2 }, [B_RSHIFT] = { "rshift", 2, 2 },
};

static const char *text_pos;            /* what follows the token */
static const char *token_start;
static int token;
static int line_number;                 /* at text_pos */
static double token_number;
static str_t *token_text;               /* T_STRING */
static char token_name[64];
static int token_builtin;

static int parse_depth;
static int no_in, no_greater;           /* "in" and ">" mean something else here */
static function_t *in_function;
static int in_loop;

static void syntax_error(void) __attribute__((noreturn));

static void syntax_error(void)
{
    source_line = line_number - (token == '\n');

    if (token == T_END)
        die("syntax error at the end of the program");

    if (token == '\n')
        die("syntax error at the end of the line");

    int len = (int)(text_pos - token_start);

    die("syntax error near '%.*s'", len > 40 ? 40 : len, token_start);
}

/* Text with escapes, as in "..." and -v name=text, up to end */
static str_t *unescape(const char *s, const char *end)
{
    buffer_t out = { 0 };

    while (s < end)
    {
        char c = *s;

        if (c == '\\' && s + 1 < end)
        {
            int e = read_escape(&s);

            if (e < 0)
            {
                e = (unsigned char)s[1];
                s += 2;

                /* Backslash, newline: the string goes on. */
                if (e == '\n')
                    continue;

                /* For a string that is to be a regular expression "\." is kept. */
                if (e != '"' && e != '\\' && e != '/')
                    buffer_add(&out, "\\", 1);
            }

            c = (char)e;
        }
        else
            s++;

        buffer_add(&out, &c, 1);
    }

    return buffer_take(&out);
}

static void read_number(void)
{
    const char *end;

    if (text_pos[0] == '0' && (text_pos[1] == 'x' || text_pos[1] == 'X') && isxdigit((unsigned char)text_pos[2]))
    {
        token_number = 0;

        for (text_pos += 2; isxdigit((unsigned char)*text_pos); text_pos++)
            token_number = token_number * 16 + (isdigit((unsigned char)*text_pos) ? *text_pos - '0' :
                                                tolower((unsigned char)*text_pos) - 'a' + 10);
        return;
    }

    token_number = scan_number(text_pos, &end);
    text_pos = end;
}

static void read_string(void)
{
    const char *start = ++text_pos;

    while (*text_pos != '"')
    {
        if (*text_pos == '\\' && text_pos[1])
        {
            text_pos++;
            line_number += *text_pos == '\n';
        }

        else if (!*text_pos || *text_pos == '\n')
        {
            source_line = line_number;
            die("a string without its closing \"");
        }

        text_pos++;
    }

    /* The one before is in the tree. */
    token_text = unescape(start, text_pos);
    text_pos++;
}

static void read_name(void)
{
    size_t len = 0;

    while (isalnum((unsigned char)text_pos[len]) || text_pos[len] == '_')
        len++;

    if (len >= sizeof(token_name))
    {
        source_line = line_number;
        die("name too long");
    }

    memcpy(token_name, text_pos, len);
    token_name[len] = '\0';
    text_pos += len;

    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
    {
        if (strcmp(token_name, words[i]) == 0)
        {
            token = T_BEGIN + (int)i;
            return;
        }
    }

    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++)
    {
        if (strcmp(token_name, builtins[i].name) == 0)
        {
            token = T_BUILTIN;
            token_builtin = (int)i;
            return;
        }
    }

    token = *text_pos == '(' ? T_CALL : T_NAME;
}

static void next_token(void)
{
    static const struct { char text[4]; int token; } operators[] =
    {
        { "**=", T_POW_SET }, { "&&", T_AND }, { "||", T_OR }, { "!~", T_NO_MATCH }, { "<=", T_LE }, { ">=", T_GE },
        { "==", T_EQ }, { "!=", T_NE }, { "++", T_INC }, { "--", T_DEC }, { ">>", T_APPEND }, { "+=", T_ADD_SET },
        { "-=", T_SUB_SET }, { "*=", T_MUL_SET }, { "/=", T_DIV_SET }, { "%=", T_MOD_SET }, { "^=", T_POW_SET },
        { "**", '^' },
    };

    for (;;)
    {
        if (*text_pos == ' ' || *text_pos == '\t' || *text_pos == '\r')
            text_pos++;
        else if (*text_pos == '\\' && text_pos[1] == '\n')
            text_pos += 2, line_number++;
        else if (*text_pos == '\\' && text_pos[1] == '\r' && text_pos[2] == '\n')
            text_pos += 3, line_number++;
        else if (*text_pos == '#')
            text_pos += strcspn(text_pos, "\n");
        else
            break;
    }

    token_start = text_pos;

    unsigned char c = (unsigned char)*text_pos;

    if (!c)
        token = T_END;
    else if (c == '\n')
    {
        token = '\n';
        text_pos++;
        line_number++;
    }
    else if (isdigit(c) || (c == '.' && isdigit((unsigned char)text_pos[1])))
    {
        token = T_NUMBER;
        read_number();
    }
    else if (c == '"')
    {
        token = T_STRING;
        read_string();
    }
    else if (isalpha(c) || c == '_')
        read_name();
    else
    {
        for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++)
        {
            size_t len = strlen(operators[i].text);

            if (strncmp(text_pos, operators[i].text, len) == 0)
            {
                token = operators[i].token;
                text_pos += len;
                return;
            }
        }

        token = c;
        text_pos++;

        if (!strchr("{}()[];,+-*/%^!<>|?:~$=", c))
            syntax_error();
    }
}

static void skip_newlines(void)
{
    while (token == '\n')
        next_token();
}

static void expect(int t)
{
    if (token != t)
        syntax_error();

    next_token();
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static node_t *new_node(node_kind_t kind, node_t *a, node_t *b)
{
    node_t *n = xrealloc(NULL, sizeof(*n));

    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->a = a;
    n->b = b;
    n->line = line_number;
    return n;
}

static node_t *new_op(node_kind_t kind, int op, node_t *a, node_t *b)
{
    node_t *n = new_node(kind, a, b);

    n->op = op;
    return n;
}

static node_t *new_const(value_t value)
{
    node_t *n = new_node(N_CONST, NULL, NULL);

    n->value = value;
    return n;
}

static node_t *parse_expr(void);
static node_t *parse_unary(void);
static node_t *parse_concat(void);

static int is_lvalue(const node_t *n)
{
    return n->kind == N_GLOBAL || n->kind == N_LOCAL || n->kind == N_FIELD || n->kind == N_INDEX;
}

/* Expressions with commas between them, up to the token end */
static node_t *parse_list(int end)
{
    node_t *list = NULL, **last = &list;

    if (token == end)
        return NULL;

    for (;;)
    {
        *last = parse_expr();
        last = &(*last)->next;

        if (token != ',')
            return list;

        next_token();
        skip_newlines();
    }
}

/* What is in parentheses: there > and in have their usual meaning. The ( has been taken. */
static node_t *parse_inside(int end)
{
    int old_in = no_in, old_greater = no_greater;

    no_in = no_greater = 0;
    skip_newlines();

    node_t *list = parse_list(end);

    skip_newlines();
    no_in = old_in;
    no_greater = old_greater;
    expect(end);
    return list;
}

static node_t *variable(const char *name)
{
    for (int i = 0; in_function && i < in_function->param_count; i++)
    {
        if (strcmp(in_function->params[i], name) == 0)
        {
            node_t *n = new_node(N_LOCAL, NULL, NULL);

            n->index = i;
            return n;
        }
    }

    node_t *n = new_node(N_GLOBAL, NULL, NULL);

    n->global = find_global(name);
    return n;
}

/* At a T_NAME: the variable or array element */
static node_t *parse_variable(void)
{
    node_t *n = variable(token_name);

    next_token();

    if (token != '[')
        return n;

    next_token();

    node_t *key = parse_inside(']');

    if (!key)
        syntax_error();

    return new_node(N_INDEX, n, key);
}

/* At a /: the regular expression it begins */
static node_t *parse_regex(void)
{
    /* The token was / or /=. */
    const char *start = token_start + 1, *s = start;

    for (int bracket = 0; *s != '/' || bracket; s++)
    {
        if (!*s || *s == '\n')
        {
            source_line = line_number;
            die("a regular expression without its closing /");
        }

        if (*s == '\\' && s[1] && s[1] != '\n')
            s++;
        else if (!bracket && *s == '[')
        {
            /* A ] that comes first is one of the characters. */
            bracket = 1;
            s += s[1] == '^';
            s += s[1] == ']';
        }
        else if (bracket && *s == '[' && s[1] == ':' && strstr(s, ":]"))
            s = strstr(s, ":]") + 1;
        else if (*s == ']')
            bracket = 0;
    }

    node_t *n = new_node(N_REGEX, NULL, NULL);
    str_t *text = str_new(start, (size_t)(s - start));

    source_line = line_number;
    n->regex = xrealloc(NULL, sizeof(*n->regex));
    compile_regex(n->regex, text);
    str_drop(text);
    text_pos = s + 1;
    next_token();
    return n;
}

static node_t *parse_primary(void);

/* After the $: binds tighter than all but ++ and -- before it */
static node_t *parse_field(void)
{
    node_t *a;
    int op = token;

    if (op == T_INC || op == T_DEC || op == '-' || op == '+' || op == '!')
    {
        next_token();
        a = parse_primary();

        if ((op == T_INC || op == T_DEC) && !is_lvalue(a))
            syntax_error();

        a = op == T_INC || op == T_DEC ? new_op(N_BEFORE, op == T_INC ? '+' : '-', a, NULL) :
            new_node(op == '-' ? N_NEGATE : op == '+' ? N_PLUS : N_NOT, a, NULL);
    }
    else
        a = parse_primary();

    return new_node(N_FIELD, a, NULL);
}

/* The variable that getline reads into, if there is one */
static node_t *parse_target(void)
{
    if (token == T_NAME)
        return parse_variable();

    if (token != '$')
        return NULL;

    next_token();
    return parse_field();
}

static node_t *parse_builtin(void)
{
    int which = token_builtin, count = 0;
    node_t *args = NULL;

    next_token();

    if (token == '(')
    {
        next_token();
        args = parse_inside(')');
    }
    else if (which != B_LENGTH)
        syntax_error();

    for (node_t *n = args; n; n = n->next)
        count++;

    if (count < builtins[which].least || count > builtins[which].most)
    {
        source_line = line_number;
        die("%s() with %d arguments", builtins[which].name, count);
    }

    node_t *third = count > 2 ? args->next->next : NULL;

    if (which == B_SUB || which == B_GSUB)
    {
        /* Something else than a variable cannot be changed, but it can be counted in. */
        if (!third)
            args->next->next = new_node(N_FIELD, new_const(number(0)), NULL);
    }

    if ((which == B_SPLIT && args->next->kind != N_GLOBAL && args->next->kind != N_LOCAL) ||
        (which == B_MATCH && third && third->kind != N_GLOBAL && third->kind != N_LOCAL))
    {
        source_line = line_number;
        die("%s() needs an array", builtins[which].name);
    }

    return new_op(N_BUILTIN, which, args, NULL);
}

static node_t *parse_primary(void)
{
    node_t *n;

    if (++parse_depth > 1000)
    {
        source_line = line_number;
        die("nested too deeply");
    }

    switch (token)
    {
        case T_NUMBER:
            n = new_const(number(token_number));
            next_token();
            break;

        case T_STRING:
            n = new_const(string(token_text));
            next_token();
            break;

        case '/':
        case T_DIV_SET:
            n = parse_regex();
            break;

        case '(':
            next_token();
            n = parse_inside(')');

            if (!n)
                syntax_error();

            if (n->next)
            {
                n = new_node(N_GROUP, n, NULL);

                /* (i, j) in array; else it must be print's list */
                if (token != T_IN && token != '\n' && token != ';' && token != '}' && token != '>' &&
                    token != T_APPEND && token != '|' && token != T_END)
                    syntax_error();
            }
            else if (is_lvalue(n) || n->kind == N_REGEX)
                /* Not to be assigned to, and "(/x/) ~ y" is about the result. */
                n = new_node(N_GROUP, n, NULL);
            break;

        case '$':
            next_token();
            n = parse_field();
            break;

        case T_NAME:
            n = parse_variable();
            break;

        case T_CALL:
            n = new_node(N_CALL, NULL, NULL);
            n->function = find_function(token_name);

            if (!n->function->line)
                n->function->line = line_number;

            next_token();
            next_token();
            n->a = parse_inside(')');
            break;

        case T_BUILTIN:
            n = parse_builtin();
            break;

        case T_GETLINE:
            n = new_node(N_GETLINE, NULL, NULL);
            next_token();
            n->a = parse_target();

            if (token == '<')
            {
                next_token();
                n->op = '<';
                n->b = parse_primary();
            }
            break;

        case '-':
        case '+':
        case '!':
        case T_INC:
        case T_DEC:
            n = parse_unary();
            break;

        default:
            syntax_error();
    }

    parse_depth--;
    return n;
}

/* A primary with ++ or an assignment after it: "x && y = 1" is x && (y = 1) */
static node_t *parse_postfix(void)
{
    static const char ops[] = "+-*/%^";
    node_t *n = parse_primary();

    if (!is_lvalue(n))
        return n;

    if (token == T_INC || token == T_DEC)
    {
        n = new_op(N_AFTER, token == T_INC ? '+' : '-', n, NULL);
        next_token();
    }
    else if (token == '=')
    {
        next_token();
        skip_newlines();
        n = new_node(N_ASSIGN, n, parse_expr());
    }
    else if (token >= T_ADD_SET && token <= T_POW_SET)
    {
        int op = ops[token - T_ADD_SET];

        next_token();
        skip_newlines();
        n = new_op(N_ASSIGN_OP, op, n, parse_expr());
    }

    return n;
}

static node_t *parse_power(void)
{
    node_t *n = parse_postfix();

    if (token != '^')
        return n;

    next_token();

    /* From the right, and 2^-1 */
    return new_op(N_ARITH, '^', n, token == '-' || token == '+' || token == '!' ? parse_unary() : parse_power());
}

static node_t *parse_unary(void)
{
    int op = token;
    node_t *n;

    if (op != '-' && op != '+' && op != '!' && op != T_INC && op != T_DEC)
        return parse_power();

    if (++parse_depth > 1000)
        syntax_error();

    next_token();

    if (op == T_INC || op == T_DEC)
    {
        n = parse_primary();

        if (!is_lvalue(n))
            syntax_error();

        n = new_op(N_BEFORE, op == T_INC ? '+' : '-', n, NULL);

        if (token == '^')
        {
            next_token();
            n = new_op(N_ARITH, '^', n, parse_unary());
        }
    }
    else
        n = new_node(op == '-' ? N_NEGATE : op == '+' ? N_PLUS : N_NOT, parse_unary(), NULL);

    parse_depth--;
    return n;
}

static node_t *parse_product(void)
{
    node_t *n = parse_unary();

    while (token == '*' || token == '/' || token == '%')
    {
        int op = token;

        next_token();
        n = new_op(N_ARITH, op, n, parse_unary());
    }

    return n;
}

static node_t *parse_sum(void)
{
    node_t *n = parse_product();

    while (token == '+' || token == '-')
    {
        int op = token;

        next_token();
        n = new_op(N_ARITH, op, n, parse_product());
    }

    return n;
}

static node_t *parse_concat(void)
{
    node_t *n = parse_sum();

    while (token == T_NUMBER || token == T_STRING || token == '$' || token == '!' || token == '(' || token == T_NAME ||
           token == T_CALL || token == T_BUILTIN || token == T_GETLINE || token == T_INC || token == T_DEC)
        n = new_node(N_CONCAT, n, parse_sum());

    return n;
}

/* "command" | getline */
static node_t *parse_piped(void)
{
    node_t *n = parse_concat();

    while (token == '|')
    {
        /* Is it getline that follows, or print's own | ? */
        const char *s = text_pos + strspn(text_pos, " \t");

        if (strncmp(s, "getline", 7) != 0 || isalnum((unsigned char)s[7]) || s[7] == '_')
            break;

        next_token();
        next_token();
        n = new_op(N_GETLINE, '|', NULL, n);
        n->a = parse_target();
    }

    return n;
}

static node_t *parse_comparison(void)
{
    node_t *n = parse_piped();

    if (token == '<' || token == T_LE || token == T_EQ || token == T_NE || token == T_GE ||
        (token == '>' && !no_greater))
    {
        int op = token;

        next_token();
        n = new_op(N_COMPARE, op, n, parse_piped());
    }

    return n;
}

static node_t *parse_match(void)
{
    node_t *n = parse_comparison();

    while (token == '~' || token == T_NO_MATCH)
    {
        int op = token == '~' ? 0 : '!';

        next_token();
        n = new_op(N_MATCH, op, n, parse_comparison());
    }

    return n;
}

static node_t *parse_in(void)
{
    node_t *n = parse_match();

    while (token == T_IN && !no_in)
    {
        next_token();

        if (token != T_NAME)
            syntax_error();

        /* (i, j) in a */
        n = new_node(N_IN, n->kind == N_GROUP ? n->a : n, variable(token_name));
        next_token();
    }

    return n;
}

static node_t *parse_and(void)
{
    node_t *n = parse_in();

    while (token == T_AND)
    {
        next_token();
        skip_newlines();
        n = new_node(N_AND, n, parse_in());
    }

    return n;
}

static node_t *parse_or(void)
{
    node_t *n = parse_and();

    while (token == T_OR)
    {
        next_token();
        skip_newlines();
        n = new_node(N_OR, n, parse_and());
    }

    return n;
}

static node_t *parse_expr(void)
{
    if (++parse_depth > 1000)
        syntax_error();

    node_t *n = parse_or();

    if (token == '?')
    {
        next_token();
        skip_newlines();
        n = new_node(N_COND, n, parse_expr());
        skip_newlines();
        expect(':');
        skip_newlines();
        n->c = parse_expr();
    }

    parse_depth--;
    return n;
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static node_t *parse_statement(void);

static int at_end(void)
{
    return token == '\n' || token == ';' || token == '}' || token == T_END;
}

static node_t *parse_print(void)
{
    node_t *n = new_node(token == T_PRINT ? N_PRINT : N_PRINTF, NULL, NULL);

    next_token();
    no_greater = 1;

    if (!at_end() && token != '>' && token != T_APPEND && token != '|')
        n->a = parse_list(T_END);

    /* print (a, b) */
    if (n->a && n->a->kind == N_GROUP && !n->a->next)
        n->a = n->a->a;

    if (token == '>' || token == T_APPEND || token == '|')
    {
        n->op = token;
        next_token();
        n->b = parse_concat();
    }

    no_greater = 0;

    if (n->kind == N_PRINTF && !n->a)
        syntax_error();

    return n;
}

/* A statement that a ; or the end of the line ends */
static node_t *parse_simple(void)
{
    node_t *n;

    switch (token)
    {
        case T_PRINT:
        case T_PRINTF:
            return parse_print();

        case T_DELETE:
            next_token();

            if (token != T_NAME)
                syntax_error();

            n = parse_variable();
            return n->kind == N_INDEX ? new_node(N_DELETE, n->a, n->b) : new_node(N_DELETE, n, NULL);

        default:
            return new_node(N_EXPR, parse_expr(), NULL);
    }
}

static void end_statement(void)
{
    if (token == ';' || token == '\n')
        next_token();
    else if (token != '}' && token != T_END)
        syntax_error();
}

static node_t *parse_block(void)
{
    node_t *n = new_node(N_BLOCK, NULL, NULL), **last = &n->a;

    expect('{');

    for (;;)
    {
        while (token == '\n' || token == ';')
            next_token();

        if (token == '}')
            break;

        *last = parse_statement();
        last = &(*last)->next;
    }

    next_token();
    return n;
}

/* The statement of an if or a loop; a lone ; is an empty one. */
static node_t *parse_body(void)
{
    skip_newlines();

    if (token == ';')
    {
        next_token();
        return new_node(N_BLOCK, NULL, NULL);
    }

    return parse_statement();
}

static node_t *parse_loop_body(void)
{
    in_loop++;

    node_t *n = parse_body();

    in_loop--;
    return n;
}

static node_t *parse_condition(void)
{
    expect('(');

    node_t *n = parse_inside(')');

    if (!n || n->next)
        syntax_error();

    return n;
}

static node_t *parse_for(void)
{
    node_t *n = new_node(N_FOR, NULL, NULL);

    next_token();
    expect('(');

    if (token != ';')
    {
        no_in = 1;
        n->d = parse_simple();
        no_in = 0;

        if (token == T_IN && n->d->kind == N_EXPR && is_lvalue(n->d->a))
        {
            node_t *each = new_node(N_FOR_IN, n->d->a, NULL);

            next_token();

            if (token != T_NAME)
                syntax_error();

            each->c = variable(token_name);
            next_token();
            expect(')');
            each->b = parse_loop_body();
            return each;
        }
    }

    expect(';');
    skip_newlines();

    if (token != ';')
        n->a = parse_expr();

    expect(';');
    skip_newlines();

    if (token != ')')
        n->c = parse_simple();

    expect(')');
    n->b = parse_loop_body();
    return n;
}

static node_t *parse_statement(void)
{
    node_t *n;
    int line = line_number;

    if (++parse_depth > 1000)
        syntax_error();

    switch (token)
    {
        case '{':
            n = parse_block();
            break;

        case T_IF:
            next_token();
            n = new_node(N_IF, parse_condition(), NULL);
            n->b = parse_body();

            /* "; else" and else on the next line */
            {
                const char *old_pos = text_pos, *old_start = token_start;
                int old_token = token, old_line = line_number;

                while (token == '\n' || token == ';')
                    next_token();

                if (token == T_ELSE)
                {
                    next_token();
                    n->c = parse_body();
                }
                else
                {
                    text_pos = old_pos;
                    token_start = old_start;
                    line_number = old_line;

                    /* These need nothing but themselves; other tokens have not been passed. */
                    if (old_token == '\n' || old_token == ';')
                        token = old_token;
                }
            }
            break;

        case T_WHILE:
            next_token();
            n = new_node(N_WHILE, parse_condition(), NULL);
            n->b = parse_loop_body();
            break;

        case T_DO:
            next_token();
            n = new_node(N_DO, NULL, NULL);
            n->b = parse_loop_body();

            while (token == '\n' || token == ';')
                next_token();

            expect(T_WHILE);
            n->a = parse_condition();
            end_statement();
            break;

        case T_FOR:
            n = parse_for();
            break;

        case T_NEXT:
        case T_NEXTFILE:
        case T_BREAK:
        case T_CONTINUE:
            n = new_node(token == T_NEXT ? N_NEXT : token == T_NEXTFILE ? N_NEXTFILE :
                         token == T_BREAK ? N_BREAK : N_CONTINUE, NULL, NULL);

            if ((token == T_BREAK || token == T_CONTINUE) && !in_loop)
                syntax_error();

            next_token();
            end_statement();
            break;

        case T_EXIT:
        case T_RETURN:
            n = new_node(token == T_EXIT ? N_EXIT : N_RETURN, NULL, NULL);

            if (token == T_RETURN && !in_function)
                syntax_error();

            next_token();

            if (!at_end())
                n->a = parse_expr();

            end_statement();
            break;

        default:
            n = parse_simple();
            end_statement();
            break;
    }

    n->line = line;
    parse_depth--;
    return n;
}

static void parse_function(void)
{
    int room = 0;

    next_token();

    if (token != T_NAME && token != T_CALL)
        syntax_error();

    function_t *f = find_function(token_name);

    if (f->defined)
    {
        source_line = line_number;
        die("function %s is there twice", token_name);
    }

    f->defined = 1;
    next_token();
    expect('(');
    skip_newlines();

    while (token != ')')
    {
        if (token != T_NAME)
            syntax_error();

        for (int i = 0; i < f->param_count; i++)
        {
            if (strcmp(f->params[i], token_name) == 0)
                syntax_error();
        }

        if (f->param_count == room)
            f->params = xrealloc(f->params, (size_t)(room += 16) * sizeof(char *));

        f->params[f->param_count++] = xstrdup(token_name);
        next_token();
        skip_newlines();

        if (token == ')')
            break;

        expect(',');
        skip_newlines();
    }

    next_token();
    skip_newlines();
    in_function = f;
    f->body = parse_block();
    in_function = NULL;
}

/* Returns 0 if the rule is only a pattern: then the line must end after it. */
static int parse_rule(rule_t ***ends)
{
    rule_t *r = xrealloc(NULL, sizeof(*r));
    int which = token == T_BEGIN ? 0 : token == T_LAST ? 2 : 1;

    memset(r, 0, sizeof(*r));

    if (which != 1)
    {
        next_token();

        if (token != '{')
            syntax_error();
    }
    else if (token != '{')
    {
        r->from = parse_expr();

        if (token == ',')
        {
            next_token();
            skip_newlines();
            r->to = parse_expr();
        }
    }

    if (token == '{')
        r->body = parse_block();
    else
        r->no_body = 1;

    *ends[which] = r;
    ends[which] = &r->next;
    return !r->no_body;
}

/* Checks the calls once all functions are known. */
static void check_calls(const node_t *n)
{
    for (; n; n = n->next)
    {
        if (n->kind == N_CALL)
        {
            int count = 0;

            for (const node_t *a = n->a; a; a = a->next)
                count++;

            source_line = n->line;

            if (!n->function->defined)
                die("there is no function %s", n->function->name);

            if (count > n->function->param_count)
                die("%s() with %d arguments, it takes %d", n->function->name, count, n->function->param_count);
        }

        check_calls(n->a);
        check_calls(n->b);
        check_calls(n->c);
        check_calls(n->d);
    }
}

static void parse_program(const char *text)
{
    rule_t **ends[3] = { &begin_rules, &main_rules, &end_rules };

    text_pos = text;
    line_number = 1;
    next_token();

    for (;;)
    {
        while (token == '\n' || token == ';')
            next_token();

        if (token == T_END)
            break;

        if (token == T_FUNC || token == T_FUNCTION)
            parse_function();
        else if (!parse_rule(ends) && token != '\n' && token != ';' && token != T_END)
            syntax_error();
    }

    for (int i = 0; i < 3; i++)
    {
        for (const rule_t *r = i == 0 ? begin_rules : i == 1 ? main_rules : end_rules; r; r = r->next)
        {
            check_calls(r->from);
            check_calls(r->to);
            check_calls(r->body);
        }
    }

    for (const function_t *f = functions; f; f = f->next)
        check_calls(f->body);

    source_line = 0;
}

#endif
