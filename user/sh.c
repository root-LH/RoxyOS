#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <signal.h>

/*
 * sh: the RoxyOS user shell.
 *
 *   sh                 interactive (line editing, history, job control);
 *                      if standard input is not the console, its lines are
 *                      run as a script
 *   sh -i              prompt for lines on standard input without line
 *                      editing or job control (telnetd's remote sessions)
 *   sh <file> [args]   run a script, one command line per line ('#' comments)
 *   sh -c "<line>"     run one command line
 *
 * Syntax:
 *   'single quotes'    literal text
 *   "double quotes"    text with \" \\ \$ escapes and $ variables expanded
 *   \c                 c taken literally (outside quotes)
 *   $?  $$             last exit code, the shell's pid
 *   $NAME  ${NAME}     environment variable ("" if unset; no word splitting)
 *   NAME=value         sets (and exports) a variable; "NAME=value cmd" sets
 *                      it for cmd only
 *   a | b | c          pipeline
 *   < f   > f   >> f   redirect stdin / stdout (truncate, append)
 *   2> f  2>> f  2>&1  redirect stderr
 *   a ; b   a && b   a || b   a &      sequence, and, or, background
 *   *  ?  [abc] [a-z] [!a]                 file name patterns (unquoted);
 *                      sorted matches, the word itself if nothing matches
 *
 * Job control (interactive): Ctrl+Z stops the foreground job, Ctrl+C ends
 * it; jobs lists them, fg [%n] continues one in the foreground, bg [%n] in
 * the background.
 *
 * Builtins: cd pwd exit help history jobs fg bg wait export unset env
 * Everything else is a program; names without '/' are searched in $PATH
 * (set to /bin at startup if it is not in the environment).
 */

#define LINE_MAX      256
#define HISTORY_SIZE  32
#define MAX_TOKENS    64
#define MAX_ARGS      MAX_TOKENS
#define MAX_PIPE      8
#define MAX_JOBS      16
#define WORDS_SIZE    4096
#define ARGS_POOL     1024      /* argv entries of one pipeline after globbing */
#define GLOB_POOL     32768     /* bytes of file names from globbing */

static int interactive = 0;
static int last_status = 0;

/* ------------------------------------------------------------------ */
/* Output helpers                                                      */
/* ------------------------------------------------------------------ */

static void write_all(int fd, const char *buf, int len)
{
    while (len > 0)
    {
        int n = write(fd, buf, (size_t)len);

        if (n <= 0)
            return;

        buf += n;
        len -= n;
    }
}

/* A small output buffer for redrawing the input line in one write. */
static char obuf[1024];
static int olen = 0;

static void oflush(void)
{
    write_all(STDOUT_FILENO, obuf, olen);
    olen = 0;
}

static void oputc(char c)
{
    if (olen == (int)sizeof(obuf))
        oflush();

    obuf[olen++] = c;
}

static void oputs(const char *s)
{
    while (*s)
        oputc(*s++);
}

/* ------------------------------------------------------------------ */
/* Line editor                                                         */
/* ------------------------------------------------------------------ */

static char history[HISTORY_SIZE][LINE_MAX];
static int history_count = 0;

static void history_add(const char *line)
{
    if (line[0] == '\0')
        return;

    if (history_count > 0 && strcmp(history[history_count - 1], line) == 0)
        return;

    if (history_count == HISTORY_SIZE)
    {
        memmove(history[0], history[1], sizeof(history[0]) * (HISTORY_SIZE - 1));
        history_count--;
    }

    strcpy(history[history_count++], line);
}

static void print_prompt(void)
{
    char cwd[PATH_MAX];

    if (!getcwd(cwd, sizeof(cwd)))
        strcpy(cwd, "?");

    printf("\033[1;32mRoxyOS\033[0m:\033[1;34m%s\033[0m$ ", cwd);
    fflush(stdout);
}

typedef struct
{
    char buf[LINE_MAX];
    int len;
    int cursor;
    int shown;          /* characters on screen after the last redraw */
} line_t;

/*
 * Redraws the input from the saved cursor position (ESC 7 right after the
 * prompt; the console keeps it in step when the screen scrolls): the text,
 * blanks over what is left of the old text, then the text up to the cursor
 * again so the cursor lands in the right place even across line wraps.
 */
static void redraw(line_t *l)
{
    oputs("\0338");

    for (int i = 0; i < l->len; i++)
        oputc(l->buf[i]);

    for (int i = l->len; i < l->shown; i++)
        oputc(' ');

    oputs("\0338");

    for (int i = 0; i < l->cursor; i++)
        oputc(l->buf[i]);

    oflush();

    l->shown = l->len;
}

static void set_line(line_t *l, const char *text)
{
    strncpy(l->buf, text, LINE_MAX - 1);
    l->buf[LINE_MAX - 1] = '\0';
    l->len = l->cursor = (int)strlen(l->buf);
    redraw(l);
}

static void complete(line_t *l);

/*
 * Reads one line with editing: Left/Right/Home/End, Backspace/Delete,
 * Up/Down history, Ctrl+A/E (start/end), Ctrl+U (erase line), Ctrl+L
 * (clear screen), Tab (completion), Ctrl+C (cancel line), Ctrl+D (end of
 * input on an empty line). Returns 0 with the line in out, or -1 at end of
 * input.
 */
static int read_line(char *out)
{
    static line_t l;
    static char draft[LINE_MAX];
    int hpos = history_count;

    l.len = l.cursor = l.shown = 0;
    l.buf[0] = '\0';

    print_prompt();
    oputs("\0337");
    oflush();

    for (;;)
    {
        int c = getkey();

        if (c < 0)
            return -1;

        switch (c)
        {
            case KEY_LEFT:
                if (l.cursor > 0)
                    l.cursor--;
                break;

            case KEY_RIGHT:
                if (l.cursor < l.len)
                    l.cursor++;
                break;

            case KEY_HOME:
            case KEY_CTRL('A'):
                l.cursor = 0;
                break;

            case KEY_END:
            case KEY_CTRL('E'):
                l.cursor = l.len;
                break;

            case KEY_UP:
            case KEY_DOWN:
            {
                int pos = hpos + (c == KEY_UP ? -1 : 1);

                if (pos < 0 || pos > history_count)
                    continue;

                if (hpos == history_count)
                    strcpy(draft, l.buf);

                hpos = pos;
                set_line(&l, pos == history_count ? draft : history[pos]);
                continue;
            }

            case '\b':
                if (l.cursor == 0)
                    continue;

                /* At the end of the line: just erase the last character. */
                if (l.cursor == l.len && l.shown == l.len)
                {
                    l.buf[--l.len] = '\0';
                    l.cursor = l.shown = l.len;
                    oputs("\b \b");
                    oflush();
                    continue;
                }

                /* Then delete the character now under the cursor. */
                l.cursor--;
                /* fall through */

            case KEY_DELETE:
                if (l.cursor >= l.len)
                    continue;

                memmove(l.buf + l.cursor, l.buf + l.cursor + 1,
                        (size_t)(l.len - l.cursor));
                l.len--;
                break;

            case KEY_CTRL('U'):
                set_line(&l, "");
                continue;

            case KEY_CTRL('L'):
                oputs("\033[2J\033[H");
                oflush();
                print_prompt();
                oputs("\0337");
                l.shown = 0;
                break;

            case KEY_CTRL('C'):
                l.cursor = l.len;
                redraw(&l);
                oputs("^C\n");
                oflush();
                out[0] = '\0';
                return 0;

            case KEY_CTRL('D'):
                if (l.len > 0)
                    continue;

                oputs("exit\n");
                oflush();
                return -1;

            case '\n':
                l.cursor = l.len;
                redraw(&l);
                oputc('\n');
                oflush();
                strcpy(out, l.buf);
                history_add(out);
                return 0;

            case '\t':
                complete(&l);
                continue;

            default:
                if (c < ' ' || c >= 0x7F || l.len >= LINE_MAX - 1)
                    continue;

                /* Typing at the end of the line: just print the character. */
                if (l.cursor == l.len && l.shown == l.len)
                {
                    l.buf[l.len++] = (char)c;
                    l.buf[l.len] = '\0';
                    l.cursor = l.shown = l.len;
                    oputc((char)c);
                    oflush();
                    continue;
                }

                memmove(l.buf + l.cursor + 1, l.buf + l.cursor,
                        (size_t)(l.len - l.cursor + 1));
                l.buf[l.cursor++] = (char)c;
                l.len++;
                break;
        }

        l.buf[l.len] = '\0';
        redraw(&l);
    }
}

/* ------------------------------------------------------------------ */
/* Tokenizer                                                           */
/* ------------------------------------------------------------------ */

typedef enum
{
    T_WORD,
    T_PIPE,         /* |  */
    T_AND,          /* && */
    T_OR,           /* || */
    T_AMP,          /* &  */
    T_SEMI,         /* ;  */
    T_IN,           /* <  */
    T_OUT,          /* >  */
    T_APPEND,       /* >> */
    T_ERR,          /* 2> */
    T_ERR_APPEND,   /* 2>> */
    T_ERR_TO_OUT,   /* 2>&1 */
} token_type_t;

typedef struct
{
    token_type_t type;
    char *word;     /* T_WORD */
} token_t;

static token_t tokens[MAX_TOKENS];
static int token_count;

/* Unquoted words are stored here, NUL-separated. */
static char words[WORDS_SIZE];
static int words_used;

static int is_special(char c)
{
    return c == '|' || c == '&' || c == ';' || c == '<' || c == '>';
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int add_token(token_type_t type, char *word)
{
    if (token_count == MAX_TOKENS)
    {
        fprintf(stderr, "sh: too many words\n");
        return -1;
    }

    tokens[token_count].type = type;
    tokens[token_count].word = word;
    token_count++;

    return 0;
}

static int word_putc(char c)
{
    if (words_used >= WORDS_SIZE - 1)
        return -1;

    words[words_used++] = c;
    return 0;
}

static int word_puts(const char *s)
{
    while (*s)
    {
        if (word_putc(*s++) != 0)
            return -1;
    }

    return 0;
}

/*
 * $? and variables are only known once the commands before them have run
 * ("a; echo $?", "export A=1; echo $A"), so the tokenizer leaves markers
 * and expand() fills them in just before each pipeline runs:
 *   STATUS_MARK                      $?
 *   VAR_MARK name VAR_END            $NAME, ${NAME}
 */
#define STATUS_MARK '\001'
#define VAR_MARK    '\002'
#define VAR_END     '\003'

/*
 * Unquoted * ? [ are file name patterns; glob_pipeline() expands words
 * holding them, after the variables.
 */
#define GLOB_STAR   '\004'
#define GLOB_ONE    '\005'
#define GLOB_SET    '\006'

static int is_name_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_name_char(char c)
{
    return is_name_start(c) || (c >= '0' && c <= '9');
}

/*
 * $?, $$, $NAME or ${NAME} at *p: appends it (or its marker) and returns
 * the characters used, 0 if this '$' is plain text, -1 if out of room.
 */
static int expand_dollar(const char *p)
{
    char num[16];

    if (p[1] == '?')
        return word_putc(STATUS_MARK) == 0 ? 2 : -1;

    if (p[1] == '$')
    {
        snprintf(num, sizeof(num), "%d", getpid());
        return word_puts(num) == 0 ? 2 : -1;
    }

    int braced = p[1] == '{';
    const char *name = p + 1 + braced;
    int len = 0;

    if (!is_name_start(name[0]))
        return 0;

    while (is_name_char(name[len]))
        len++;

    if (braced && name[len] != '}')
        return 0;

    if (word_putc(VAR_MARK) != 0)
        return -1;

    for (int i = 0; i < len; i++)
    {
        if (word_putc(name[i]) != 0)
            return -1;
    }

    if (word_putc(VAR_END) != 0)
        return -1;

    return 1 + braced + len + braced;
}

/* Splits line into tokens. Returns 0, or -1 (message printed). */
static int tokenize(const char *line)
{
    const char *p = line;

    token_count = 0;
    words_used = 0;

    for (;;)
    {
        while (is_space(*p))
            p++;

        if (*p == '\0' || *p == '#')
            return 0;

        /* 2> 2>> 2>&1 (only at the start of a word) */
        if (p[0] == '2' && p[1] == '>')
        {
            if (p[2] == '&' && p[3] == '1')
            {
                if (add_token(T_ERR_TO_OUT, 0) != 0)
                    return -1;
                p += 4;
            }
            else if (p[2] == '>')
            {
                if (add_token(T_ERR_APPEND, 0) != 0)
                    return -1;
                p += 3;
            }
            else
            {
                if (add_token(T_ERR, 0) != 0)
                    return -1;
                p += 2;
            }
            continue;
        }

        if (is_special(*p))
        {
            token_type_t type;

            if (p[0] == '|' && p[1] == '|')      type = T_OR,     p += 2;
            else if (p[0] == '&' && p[1] == '&') type = T_AND,    p += 2;
            else if (p[0] == '>' && p[1] == '>') type = T_APPEND, p += 2;
            else if (p[0] == '|')                type = T_PIPE,   p++;
            else if (p[0] == '&')                type = T_AMP,    p++;
            else if (p[0] == ';')                type = T_SEMI,   p++;
            else if (p[0] == '<')                type = T_IN,     p++;
            else                                 type = T_OUT,    p++;

            if (add_token(type, 0) != 0)
                return -1;
            continue;
        }

        /* A word: runs of plain, quoted and escaped text. */
        char *start = words + words_used;

        while (*p && !is_space(*p) && !is_special(*p))
        {
            int r = 0;

            if (*p == '\'')
            {
                const char *end = strchr(p + 1, '\'');

                if (!end)
                {
                    fprintf(stderr, "sh: missing closing '\n");
                    return -1;
                }

                for (p++; p < end && r == 0; p++)
                    r = word_putc(*p);

                p = end + 1;
            }
            else if (*p == '"')
            {
                for (p++; *p && *p != '"' && r >= 0; )
                {
                    if (*p == '\\' && (p[1] == '"' || p[1] == '\\' || p[1] == '$'))
                    {
                        r = word_putc(p[1]);
                        p += 2;
                    }
                    else if (*p == '$' && (r = expand_dollar(p)) > 0)
                    {
                        p += r;
                        r = 0;
                    }
                    else
                    {
                        r = word_putc(*p++);
                    }
                }

                if (*p != '"')
                {
                    fprintf(stderr, "sh: missing closing \"\n");
                    return -1;
                }

                p++;
            }
            else if (*p == '\\' && p[1])
            {
                r = word_putc(p[1]);
                p += 2;
            }
            else if (*p == '$' && (r = expand_dollar(p)) > 0)
            {
                p += r;
                r = 0;
            }
            else if (*p == '*' || *p == '?' || *p == '[')
            {
                r = word_putc(*p == '*' ? GLOB_STAR : *p == '?' ? GLOB_ONE : GLOB_SET);
                p++;
            }
            else
            {
                r = word_putc(*p++);
            }

            if (r < 0)
            {
                fprintf(stderr, "sh: line too long\n");
                return -1;
            }
        }

        if (word_putc('\0') != 0 || add_token(T_WORD, start) != 0)
            return -1;
    }
}

/* ------------------------------------------------------------------ */
/* Parser                                                              */
/* ------------------------------------------------------------------ */

typedef struct
{
    char **argv;            /* words, or the globbed list (glob_pipeline) */
    char *words[MAX_ARGS + 1];
    int argc;
    char *in;               /* < file */
    char *out;              /* > file */
    int out_append;
    char *err;              /* 2> file */
    int err_append;
    int err_to_out;         /* 2>&1 */
} command_t;

typedef struct
{
    command_t cmds[MAX_PIPE];
    int count;
} pipeline_t;

static int syntax_error(const char *what)
{
    fprintf(stderr, "sh: syntax error: %s\n", what);
    return -1;
}

/*
 * Parses tokens[*pos..] up to a ; && || & (or the end) into p.
 * Returns 0 and leaves *pos at the separator, or -1.
 */
static int parse_pipeline(int *pos, pipeline_t *p)
{
    int i = *pos;

    memset(p, 0, sizeof(*p));
    p->count = 1;

    for (int c = 0; c < MAX_PIPE; c++)
        p->cmds[c].argv = p->cmds[c].words;

    for (; i < token_count; i++)
    {
        token_t *t = &tokens[i];
        command_t *cmd = &p->cmds[p->count - 1];

        if (t->type == T_AND || t->type == T_OR || t->type == T_AMP || t->type == T_SEMI)
            break;

        switch (t->type)
        {
            case T_WORD:
                if (cmd->argc == MAX_ARGS)
                    return syntax_error("too many arguments");

                cmd->argv[cmd->argc++] = t->word;
                break;

            case T_PIPE:
                if (cmd->argc == 0)
                    return syntax_error("empty command before |");

                if (p->count == MAX_PIPE)
                    return syntax_error("pipeline too long");

                p->count++;
                break;

            case T_ERR_TO_OUT:
                cmd->err_to_out = 1;
                cmd->err = 0;
                break;

            default:        /* redirections take the next word */
                if (i + 1 >= token_count || tokens[i + 1].type != T_WORD)
                    return syntax_error("missing file name after redirection");

                char *file = tokens[++i].word;

                if (t->type == T_IN)
                    cmd->in = file;
                else if (t->type == T_OUT || t->type == T_APPEND)
                    cmd->out = file, cmd->out_append = t->type == T_APPEND;
                else
                    cmd->err = file, cmd->err_append = t->type == T_ERR_APPEND,
                    cmd->err_to_out = 0;
                break;
        }
    }

    if (p->cmds[p->count - 1].argc == 0)
    {
        /* Nothing at all before a separator is an error unless it is the whole line. */
        if (p->count > 1)
            return syntax_error("empty command after |");

        command_t *c = &p->cmds[0];

        if (c->in || c->out || c->err || c->err_to_out)
            return syntax_error("redirection without a command");

        p->count = 0;
    }

    *pos = i;

    return 0;
}

/* Words with $? and $NAME filled in, for the pipeline about to run. */
static char expanded[WORDS_SIZE];
static int expanded_used;

static char *expand(char *word)
{
    if (!word || (!strchr(word, STATUS_MARK) && !strchr(word, VAR_MARK)))
        return word;

    char num[16];
    char *out = expanded + expanded_used;
    int room = WORDS_SIZE - expanded_used, n = 0;

    snprintf(num, sizeof(num), "%d", last_status);

    for (const char *p = word; *p; p++)
    {
        const char *add = p;
        int len = 1;

        if (*p == STATUS_MARK)
        {
            add = num;
            len = (int)strlen(num);
        }
        else if (*p == VAR_MARK)
        {
            char name[64];
            const char *end = strchr(p, VAR_END);
            int name_len = (int)(end - p - 1);

            if (name_len >= (int)sizeof(name))
                name_len = sizeof(name) - 1;

            memcpy(name, p + 1, (size_t)name_len);
            name[name_len] = '\0';

            add = getenv(name);

            if (!add)
                add = "";

            len = (int)strlen(add);
            p = end;
        }

        if (n + len >= room)
        {
            fprintf(stderr, "sh: expanded line too long\n");
            break;
        }

        memcpy(out + n, add, (size_t)len);
        n += len;
    }

    out[n] = '\0';
    expanded_used += n + 1;

    return out;
}

static void expand_pipeline(pipeline_t *p)
{
    expanded_used = 0;

    for (int c = 0; c < p->count; c++)
    {
        command_t *cmd = &p->cmds[c];

        for (int a = 0; a < cmd->argc; a++)
            cmd->argv[a] = expand(cmd->argv[a]);

        cmd->in = expand(cmd->in);
        cmd->out = expand(cmd->out);
        cmd->err = expand(cmd->err);
    }
}

/* ------------------------------------------------------------------ */
/* File name patterns                                                  */
/* ------------------------------------------------------------------ */

static int has_glob(const char *word)
{
    for (; word && *word; word++)
    {
        if (*word == GLOB_STAR || *word == GLOB_ONE || *word == GLOB_SET)
            return 1;
    }

    return 0;
}

/* Turns the pattern markers of word back into the characters typed. */
static void unglob(char *word)
{
    for (; word && *word; word++)
    {
        if (*word == GLOB_STAR)
            *word = '*';
        else if (*word == GLOB_ONE)
            *word = '?';
        else if (*word == GLOB_SET)
            *word = '[';
    }
}

/*
 * Does name match pattern p (one path component)? * any run, ? any one
 * character, [abc] [a-z] one of them, [!...] or [^...] none of them; a [
 * without its ] is a plain [.
 */
static int glob_match(const char *p, const char *s)
{
    for (; *p; p++, s++)
    {
        if (*p == GLOB_STAR)
        {
            while (p[1] == GLOB_STAR)
                p++;

            if (!p[1])
                return 1;

            for (; *s; s++)
            {
                if (glob_match(p + 1, s))
                    return 1;
            }

            return 0;
        }

        if (!*s)
            return 0;

        if (*p == GLOB_ONE)
            continue;

        if (*p == GLOB_SET)
        {
            const char *q = p + 1;
            int negate = 0, hit = 0;

            if (*q == '!' || *q == '^')
                negate = 1, q++;

            const char *first = q;

            /* A ] right after [ or [! is part of the set. */
            while (*q && (*q != ']' || q == first))
            {
                if (q[1] == '-' && q[2] && q[2] != ']')
                {
                    if (*s >= q[0] && *s <= q[2])
                        hit = 1;
                    q += 3;
                }
                else
                {
                    if (*s == *q)
                        hit = 1;
                    q++;
                }
            }

            if (*q != ']')
            {
                if (*s != '[')
                    return 0;
                continue;
            }

            if (hit == negate)
                return 0;

            p = q;
            continue;
        }

        if (*p != *s)
            return 0;
    }

    return *s == '\0';
}

static char *glob_args[ARGS_POOL];
static int glob_argc;
static char glob_pool[GLOB_POOL];
static int glob_pool_used;
static int glob_overflow;

static void glob_add(const char *path)
{
    int len = (int)strlen(path);

    if (glob_argc >= ARGS_POOL - 1 || glob_pool_used + len + 1 > GLOB_POOL)
    {
        glob_overflow = 1;
        return;
    }

    char *copy = glob_pool + glob_pool_used;

    memcpy(copy, path, (size_t)len + 1);
    glob_pool_used += len + 1;
    glob_args[glob_argc++] = copy;
}

/*
 * Matches the components of pat below path (path[0..len), as typed so
 * far: "", "/", "src/") and adds what exists.
 */
static void glob_walk(char *path, int len, const char *pat)
{
    const char *slash = strchr(pat, '/');
    int clen = slash ? (int)(slash - pat) : (int)strlen(pat);
    char comp[LINE_MAX];

    if (len + clen + 2 >= PATH_MAX)
        return;

    memcpy(comp, pat, (size_t)clen);
    comp[clen] = '\0';

    if (!has_glob(comp))
    {
        struct stat st;

        memcpy(path + len, comp, (size_t)clen);
        len += clen;

        if (slash)
        {
            path[len++] = '/';
            path[len] = '\0';
            glob_walk(path, len, slash + 1);
        }
        else
        {
            path[len] = '\0';

            if (stat(path, &st) == 0)
                glob_add(path);
        }
        return;
    }

    path[len] = '\0';

    DIR *dir = opendir(len ? path : ".");
    struct dirent *e;

    if (!dir)
        return;

    while ((e = readdir(dir)) != NULL)
    {
        /* Hidden names only for a pattern that starts with a dot. */
        if (e->d_name[0] == '.' && comp[0] != '.')
            continue;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;

        if (!glob_match(comp, e->d_name))
            continue;

        int nlen = (int)strlen(e->d_name);

        if (len + nlen + 2 >= PATH_MAX)
            continue;

        memcpy(path + len, e->d_name, (size_t)nlen + 1);

        if (!slash)
            glob_add(path);
        else if (e->d_type == DT_DIR)
        {
            path[len + nlen] = '/';
            path[len + nlen + 1] = '\0';
            glob_walk(path, len + nlen + 1, slash + 1);
        }
    }

    closedir(dir);
    path[len] = '\0';
}

static int glob_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Adds the sorted matches of pattern; returns how many. */
static int glob_word(const char *pattern)
{
    char path[PATH_MAX];
    int first = glob_argc;

    path[0] = '\0';

    if (pattern[0] == '/')
    {
        strcpy(path, "/");
        glob_walk(path, 1, pattern + 1);
    }
    else
    {
        glob_walk(path, 0, pattern);
    }

    qsort(glob_args + first, (size_t)(glob_argc - first), sizeof(char *), glob_cmp);

    return glob_argc - first;
}

static int is_assignment(const char *word);

/* A redirection target: the only match, the word itself, or -1 if ambiguous. */
static int glob_target(char **target)
{
    if (!has_glob(*target))
        return 0;

    int first = glob_argc;
    int n = glob_word(*target);

    unglob(*target);

    if (n == 1)
        *target = glob_args[first];
    else if (n > 1)
    {
        fprintf(stderr, "sh: %s: ambiguous redirect\n", *target);
        return -1;
    }

    glob_argc = first;
    return 0;
}

/*
 * Expands the patterns of each command's words into glob_args (leading
 * NAME=value words stay as typed). Returns 0, or -1 (message printed).
 */
static int glob_pipeline(pipeline_t *p)
{
    glob_argc = glob_pool_used = glob_overflow = 0;

    for (int c = 0; c < p->count; c++)
    {
        command_t *cmd = &p->cmds[c];
        int any = 0;

        for (int a = 0; a < cmd->argc; a++)
            any |= has_glob(cmd->argv[a]);

        if (glob_target(&cmd->in) != 0 || glob_target(&cmd->out) != 0 ||
            glob_target(&cmd->err) != 0)
            return -1;

        if (!any)
            continue;

        char **argv = glob_args + glob_argc;
        int start = glob_argc;
        int assigning = 1;

        for (int a = 0; a < cmd->argc; a++)
        {
            char *word = cmd->argv[a];

            assigning = assigning && is_assignment(word);

            if (!assigning && has_glob(word) && glob_word(word) > 0)
                continue;

            unglob(word);

            if (glob_argc >= ARGS_POOL - 1)
                glob_overflow = 1;
            else
                glob_args[glob_argc++] = word;
        }

        if (glob_overflow)
        {
            fprintf(stderr, "sh: too many file names\n");
            return -1;
        }

        glob_args[glob_argc++] = 0;
        cmd->argv = argv;
        cmd->argc = glob_argc - start - 1;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Redirections                                                        */
/* ------------------------------------------------------------------ */

static int redirect(const char *file, int flags, int target)
{
    int fd = open(file, flags);

    if (fd < 0)
    {
        fprintf(stderr, "sh: %s: cannot open\n", file);
        return -1;
    }

    if (fd != target)
    {
        dup2(fd, target);
        close(fd);
    }

    return 0;
}

/* Applies cmd's redirections to this process's descriptors 0~2. */
static int apply_redirections(const command_t *cmd)
{
    if (cmd->in && redirect(cmd->in, O_RDONLY, STDIN_FILENO) != 0)
        return -1;

    if (cmd->out && redirect(cmd->out, O_WRONLY | O_CREAT |
                             (cmd->out_append ? O_APPEND : O_TRUNC), STDOUT_FILENO) != 0)
        return -1;

    if (cmd->err && redirect(cmd->err, O_WRONLY | O_CREAT |
                             (cmd->err_append ? O_APPEND : O_TRUNC), STDERR_FILENO) != 0)
        return -1;

    if (cmd->err_to_out)
        dup2(STDOUT_FILENO, STDERR_FILENO);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Jobs                                                                */
/* ------------------------------------------------------------------ */

/*
 * A job: the processes of one pipeline, in one process group. Background
 * jobs (&) and, in an interactive shell, foreground jobs too: Ctrl+Z
 * leaves a foreground job stopped here for fg / bg.
 */
typedef struct
{
    int used;
    int pgid;
    int pids[MAX_PIPE];
    int done[MAX_PIPE];     /* this process has exited */
    int count;
    int remaining;          /* processes not yet exited */
    int status;             /* wait status of the last command (sys/wait.h) */
    int stopped;
    int foreground;         /* the shell is waiting for it */
    char text[48];
} job_t;

static job_t jobs[MAX_JOBS];
static int current_job = -1;    /* the job fg / bg use by default ('+') */
static int interrupted;         /* the last foreground job ended by Ctrl+C or kill */

static void describe(const pipeline_t *p, char *buf, int size)
{
    buf[0] = '\0';

    for (int c = 0; c < p->count; c++)
    {
        for (int a = 0; a < p->cmds[c].argc; a++)
        {
            int len = (int)strlen(buf);

            snprintf(buf + len, (size_t)(size - len), "%s%s",
                     len ? " " : "", p->cmds[c].argv[a]);
        }

        if (c + 1 < p->count)
        {
            int len = (int)strlen(buf);
            snprintf(buf + len, (size_t)(size - len), " |");
        }
    }
}

static int job_new(void)
{
    for (int j = 0; j < MAX_JOBS; j++)
    {
        if (!jobs[j].used)
        {
            memset(&jobs[j], 0, sizeof(jobs[j]));
            jobs[j].used = 1;
            return j;
        }
    }

    return -1;
}

static void job_free(int j)
{
    jobs[j].used = 0;

    if (current_job != j)
        return;

    /* The most recent job left becomes the current one. */
    current_job = -1;

    for (int k = MAX_JOBS - 1; k >= 0; k--)
    {
        if (jobs[k].used)
        {
            current_job = k;
            break;
        }
    }
}

static void job_print(int j, const char *state)
{
    printf("[%d]%c  %-22s %s\n", j + 1, j == current_job ? '+' : ' ', state, jobs[j].text);
}

/*
 * Records what waitpid() said about pid: it stopped, or it exited. A job
 * not in the foreground is reported when it stops or ends. Returns 1 if
 * pid belonged to a job.
 */
static int job_event(int pid, int status)
{
    for (int j = 0; j < MAX_JOBS; j++)
    {
        job_t *job = &jobs[j];

        if (!job->used)
            continue;

        for (int k = 0; k < job->count; k++)
        {
            if (job->pids[k] != pid || job->done[k])
                continue;

            if (WIFSTOPPED(status))
            {
                if (!job->stopped)
                {
                    job->stopped = 1;
                    current_job = j;

                    if (!job->foreground)
                        job_print(j, "Stopped");
                }
                return 1;
            }

            job->done[k] = 1;

            if (k == job->count - 1)
                job->status = status;

            if (--job->remaining == 0 && !job->foreground)
            {
                char state[24];

                if (job->status == 0)
                    strcpy(state, "Done");
                else if (WIFSIGNALED(job->status))
                    snprintf(state, sizeof(state), "%s", strsignal(WTERMSIG(job->status)));
                else
                    snprintf(state, sizeof(state), "Exit %d", WEXITSTATUS(job->status));

                job_print(j, state);
                job_free(j);
            }

            return 1;
        }
    }

    return 0;
}

/* Collects background jobs that have stopped or finished (without blocking). */
static void reap_jobs(void)
{
    int pid, status;

    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED)) > 0)
        job_event(pid, status);
}

/*
 * Gives job j the console and waits until it exits or stops. Returns the
 * exit code of its last command, or 128 + the stop signal.
 */
static int job_wait(int j)
{
    job_t *job = &jobs[j];
    int stop_sig = 0;

    job->foreground = 1;
    tcsetpgrp(job->pgid);

    while (job->remaining > 0 && !job->stopped)
    {
        int status;
        int pid = waitpid(-1, &status, WUNTRACED);

        if (pid < 0)
            break;

        if (WIFSTOPPED(status))
            stop_sig = WSTOPSIG(status);

        job_event(pid, status);
    }

    /* While the shell reads input, Ctrl+C and Ctrl+Z come to it as keys. */
    tcsetpgrp(0);
    job->foreground = 0;

    if (job->stopped)
    {
        /* The terminal echoed ^Z and no newline (as on Linux). */
        if (stop_sig == SIGTSTP)
            putchar('\n');

        job_print(j, "Stopped");
        return 128 + (stop_sig ? stop_sig : SIGTSTP);
    }

    int status = job->remaining > 0 ? WEXIT_STATUS(1) : job->status;
    int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;

    interrupted = sig == SIGINT || sig == SIGQUIT || sig == SIGKILL;

    /* Like other shells: say why, except for Ctrl+C (just end the ^C line) and a broken pipe. */
    if (sig == SIGINT)
        putchar('\n');
    else if (sig && sig != SIGPIPE)
        printf("%s\n", strsignal(sig));

    job_free(j);

    return WEXITCODE(status);
}

/* A job number from "%n", "n", "%+" / "%%" or nothing (the current job); -1 if none. */
static int job_find(int argc, char **argv, const char *who)
{
    int j = current_job;

    if (argc > 1)
    {
        const char *spec = argv[1];

        if (spec[0] == '%')
            spec++;

        if (strcmp(spec, "+") == 0 || strcmp(spec, "%") == 0 || spec[0] == '\0')
            j = current_job;
        else
            j = atoi(spec) - 1;
    }

    if (j < 0 || j >= MAX_JOBS || !jobs[j].used)
    {
        fprintf(stderr, "%s: %s: no such job\n", who, argc > 1 ? argv[1] : "current");
        return -1;
    }

    return j;
}

/* ------------------------------------------------------------------ */
/* Builtins                                                            */
/* ------------------------------------------------------------------ */

static int builtin_cd(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : getenv("HOME");

    if (!dir || !*dir)
        dir = "/";

    if (chdir(dir) != 0)
    {
        fprintf(stderr, "cd: %s: %s\n", dir, strerror(errno));
        return 1;
    }

    return 0;
}

static int builtin_pwd(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    char cwd[PATH_MAX];

    if (!getcwd(cwd, sizeof(cwd)))
        return 1;

    printf("%s\n", cwd);
    return 0;
}

static int builtin_exit(int argc, char **argv)
{
    static int warned;
    int stopped = 0;

    for (int j = 0; j < MAX_JOBS; j++)
        stopped |= jobs[j].used && jobs[j].stopped;

    /* Stopped jobs would be hung up (SIGHUP) when the shell is gone: warn once. */
    if (stopped && !warned)
    {
        warned = 1;
        fprintf(stderr, "There are stopped jobs.\n");
        return 1;
    }

    fflush(stdout);
    exit(argc > 1 ? atoi(argv[1]) : last_status);
}

static int builtin_history(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    for (int i = 0; i < history_count; i++)
        printf("%3d  %s\n", i + 1, history[i]);

    return 0;
}

static int builtin_jobs(int argc, char **argv)
{
    int pgids = argc > 1 && strcmp(argv[1], "-l") == 0;

    reap_jobs();

    for (int j = 0; j < MAX_JOBS; j++)
    {
        if (!jobs[j].used)
            continue;

        if (pgids)
            printf("[%d]%c %5d  %-8s %s\n", j + 1, j == current_job ? '+' : ' ',
                   jobs[j].pgid, jobs[j].stopped ? "Stopped" : "Running", jobs[j].text);
        else
            job_print(j, jobs[j].stopped ? "Stopped" : "Running");
    }

    return 0;
}

/* fg [%n]: continues a job in the foreground and waits for it. */
static int builtin_fg(int argc, char **argv)
{
    if (!interactive)
    {
        fprintf(stderr, "fg: no job control\n");
        return 1;
    }

    int j = job_find(argc, argv, "fg");

    if (j < 0)
        return 1;

    current_job = j;
    printf("%s\n", jobs[j].text);
    fflush(stdout);

    if (jobs[j].stopped)
    {
        jobs[j].stopped = 0;
        kill(-jobs[j].pgid, SIGCONT);
    }

    return job_wait(j);
}

/* bg [%n]: continues a stopped job in the background. */
static int builtin_bg(int argc, char **argv)
{
    int j = job_find(argc, argv, "bg");

    if (j < 0)
        return 1;

    if (!jobs[j].stopped)
    {
        fprintf(stderr, "bg: job %d already in background\n", j + 1);
        return 0;
    }

    current_job = j;
    jobs[j].stopped = 0;
    kill(-jobs[j].pgid, SIGCONT);
    printf("[%d]+ %s &\n", j + 1, jobs[j].text);

    return 0;
}

/* wait: until every running background job has ended (stopped ones are skipped). */
static int builtin_wait(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    for (;;)
    {
        int running = 0;

        for (int j = 0; j < MAX_JOBS; j++)
            running |= jobs[j].used && !jobs[j].stopped;

        if (!running)
            break;

        int status;
        int pid = waitpid(-1, &status, WUNTRACED);

        if (pid < 0)
            break;

        job_event(pid, status);
    }

    return 0;
}

/* NAME=value: a word that sets a variable (NAME is a valid name). */
static int is_assignment(const char *word)
{
    if (!is_name_start(word[0]))
        return 0;

    while (is_name_char(*word))
        word++;

    return *word == '=';
}

/* Sets NAME=value in the environment (inherited by every later command). */
static int assign(const char *word)
{
    const char *eq = strchr(word, '=');
    char name[64];
    size_t len = (size_t)(eq - word);

    if (len >= sizeof(name))
    {
        fprintf(stderr, "sh: variable name too long\n");
        return 1;
    }

    memcpy(name, word, len);
    name[len] = '\0';

    if (setenv(name, eq + 1, 1) != 0)
    {
        fprintf(stderr, "sh: %s: %s\n", name, strerror(errno));
        return 1;
    }

    return 0;
}

/* Leading NAME=value words of cmd. */
static int count_assignments(const command_t *cmd)
{
    int n = 0;

    while (n < cmd->argc && is_assignment(cmd->argv[n]))
        n++;

    return n;
}

static int builtin_env(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    for (char **e = environ; *e; e++)
        printf("%s\n", *e);

    return 0;
}

/* export NAME=value... sets; export NAME is accepted (everything is exported); no args lists. */
static int builtin_export(int argc, char **argv)
{
    int status = 0;

    if (argc == 1)
    {
        for (char **e = environ; *e; e++)
            printf("export %s\n", *e);

        return 0;
    }

    for (int i = 1; i < argc; i++)
    {
        if (is_assignment(argv[i]))
        {
            status |= assign(argv[i]);
        }
        else if (!is_name_start(argv[i][0]))
        {
            fprintf(stderr, "export: %s: not a valid name\n", argv[i]);
            status = 1;
        }
    }

    return status;
}

static int builtin_unset(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        unsetenv(argv[i]);

    return 0;
}

static int builtin_help(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    printf("RoxyOS shell. Builtins: cd [dir]  pwd  exit [code]  history  help\n"
           "  jobs [-l]  fg [%%n]  bg [%%n]  wait   (Ctrl+Z stops the foreground job)\n"
           "  export NAME=value  unset NAME  env\n"
           "Programs (ls /bin): ls cat echo cp mv rm mkdir rmdir touch stat hexdump\n"
           "  wc grep head tail more cmp edit ps kill free df uptime date lspci clear\n"
           "  sleep reboot shutdown sh ...\n"
           "Develop: edit x.c; tcc x.c -o x; make x; tcc x.c 2>&1 | more\n"
           "         cd /usr/src; make check   (rebuild libc and tcc itself)\n"
           "Syntax: 'quoted' \"quoted $?\" \\c   a | b   < in  > out  >> out  2> err  2>&1\n"
           "        a ; b   a && b   a || b   a &   $? (last exit code)   * ? [a-z] (file names)\n"
           "        $NAME ${NAME}  NAME=value  NAME=value cmd   (commands from $PATH)\n"
           "Keys:   Left/Right Home/End Del, Up/Down history, Tab completes, Ctrl+A/E/U/L,\n"
           "        Ctrl+C cancels the line or ends the running job, Ctrl+Z stops it,\n"
           "        Ctrl+D exits\n");

    return 0;
}

typedef struct
{
    const char *name;
    int (*fn)(int argc, char **argv);
} builtin_t;

static const builtin_t builtins[] =
{
    { "cd",      builtin_cd      },
    { "pwd",     builtin_pwd     },
    { "exit",    builtin_exit    },
    { "history", builtin_history },
    { "jobs",    builtin_jobs    },
    { "fg",      builtin_fg      },
    { "bg",      builtin_bg      },
    { "wait",    builtin_wait    },
    { "help",    builtin_help    },
    { "export",  builtin_export  },
    { "unset",   builtin_unset   },
    { "env",     builtin_env     },
};

static const builtin_t *find_builtin(const char *name)
{
    for (unsigned i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++)
    {
        if (strcmp(builtins[i].name, name) == 0)
            return &builtins[i];
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Tab completion                                                      */
/* ------------------------------------------------------------------ */

/*
 * Tab completes the word before the cursor:
 *   - the first word of a command (no '/'): builtins and programs in $PATH
 *   - $NAME: environment variables
 *   - anything else: files, relative to the directory part of the word
 * One match is inserted whole (then ' ', or '/' for a directory); several
 * are completed as far as they agree, and when that adds nothing they are
 * listed under the line. Inserted text is escaped for the quoting in
 * effect at the cursor.
 */

#define COMP_MAX       512
#define COMP_POOL      16384
#define SCREEN_COLS    80

typedef struct
{
    const char *name;
    int dir;
} cand_t;

static cand_t cands[COMP_MAX];
static int cand_count;
static int cand_truncated;
static char cand_pool[COMP_POOL];
static int cand_pool_used;

static void cand_add(const char *name, int len, int dir)
{
    if (cand_count == COMP_MAX || cand_pool_used + len + 1 > COMP_POOL)
    {
        cand_truncated = 1;
        return;
    }

    char *copy = cand_pool + cand_pool_used;

    memcpy(copy, name, (size_t)len);
    copy[len] = '\0';
    cand_pool_used += len + 1;

    cands[cand_count].name = copy;
    cands[cand_count].dir = dir;
    cand_count++;
}

static int cand_cmp(const void *a, const void *b)
{
    return strcmp(((const cand_t *)a)->name, ((const cand_t *)b)->name);
}

/* Sorts the candidates and drops repeats (a builtin also in $PATH, ...). */
static void cand_sort(void)
{
    int out = 0;

    qsort(cands, (size_t)cand_count, sizeof(cands[0]), cand_cmp);

    for (int i = 0; i < cand_count; i++)
    {
        if (out > 0 && strcmp(cands[out - 1].name, cands[i].name) == 0)
            continue;

        cands[out++] = cands[i];
    }

    cand_count = out;
}

/* Entries of dir starting with prefix; dot files only if prefix asks. */
static void collect_dir(const char *dir, const char *prefix, int files_only)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int plen = (int)strlen(prefix);

    if (!d)
        return;

    while ((e = readdir(d)) != NULL)
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;

        if (e->d_name[0] == '.' && prefix[0] != '.')
            continue;

        if (strncmp(e->d_name, prefix, (size_t)plen) != 0)
            continue;

        if (files_only && e->d_type != DT_REG)
            continue;

        cand_add(e->d_name, (int)strlen(e->d_name), e->d_type == DT_DIR);
    }

    closedir(d);
}

static void collect_commands(const char *prefix)
{
    int plen = (int)strlen(prefix);

    for (unsigned i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++)
    {
        if (strncmp(builtins[i].name, prefix, (size_t)plen) == 0)
            cand_add(builtins[i].name, (int)strlen(builtins[i].name), 0);
    }

    const char *path = getenv("PATH");
    char dir[PATH_MAX];

    while (path && *path)
    {
        const char *end = strchr(path, ':');
        int len = end ? (int)(end - path) : (int)strlen(path);

        if (len > 0 && len < (int)sizeof(dir))
        {
            memcpy(dir, path, (size_t)len);
            dir[len] = '\0';
            collect_dir(dir, prefix, 1);
        }

        path = end ? end + 1 : NULL;
    }
}

static void collect_variables(const char *prefix)
{
    int plen = (int)strlen(prefix);

    for (char **e = environ; e && *e; e++)
    {
        const char *eq = strchr(*e, '=');
        int len = eq ? (int)(eq - *e) : (int)strlen(*e);

        if (len >= plen && strncmp(*e, prefix, (size_t)plen) == 0)
            cand_add(*e, len, 0);
    }
}

/* Inserts text at the cursor; returns 0 if the line is too full. */
static int line_insert(line_t *l, const char *text, int len)
{
    if (l->len + len > LINE_MAX - 1)
        return 0;

    memmove(l->buf + l->cursor + len, l->buf + l->cursor,
            (size_t)(l->len - l->cursor + 1));
    memcpy(l->buf + l->cursor, text, (size_t)len);
    l->cursor += len;
    l->len += len;

    return 1;
}

/* Inserts name[from..] escaped for the quote the cursor is in (0: none). */
static int insert_escaped(line_t *l, const char *name, int from, char quote)
{
    char buf[LINE_MAX * 2];
    int n = 0;

    for (int i = from; name[i] && n < (int)sizeof(buf) - 2; i++)
    {
        char c = name[i];

        if (quote == 0 && (is_space(c) || is_special(c) || strchr("'\"\\$#*?[", c)))
            buf[n++] = '\\';
        else if (quote == '"' && strchr("\"\\$", c))
            buf[n++] = '\\';

        buf[n++] = c;
    }

    return line_insert(l, buf, n);
}

/* Lists the candidates in columns under the line, then redraws the prompt. */
static void list_candidates(line_t *l)
{
    int width = 0;

    for (int i = 0; i < cand_count; i++)
    {
        int w = (int)strlen(cands[i].name) + cands[i].dir;

        if (w > width)
            width = w;
    }

    width += 2;

    int cols = SCREEN_COLS / width;

    if (cols < 1)
        cols = 1;

    int rows = (cand_count + cols - 1) / cols;
    int cursor = l->cursor;

    l->cursor = l->len;
    redraw(l);
    oputc('\n');

    for (int r = 0; r < rows; r++)
    {
        for (int c = 0; c < cols; c++)
        {
            int i = c * rows + r;

            if (i >= cand_count)
                break;

            int w = (int)strlen(cands[i].name) + cands[i].dir;

            oputs(cands[i].name);

            if (cands[i].dir)
                oputc('/');

            /* Pad to the column, except after the last one on the row. */
            if (c + 1 < cols && (c + 1) * rows + r < cand_count)
            {
                for (; w < width; w++)
                    oputc(' ');
            }
        }

        oputc('\n');
    }

    if (cand_truncated)
        oputs("(more not shown)\n");

    oflush();
    print_prompt();
    oputs("\0337");
    l->shown = 0;
    l->cursor = cursor;
    redraw(l);
}

static void complete(line_t *l)
{
    /*
     * Walk the line up to the cursor with the tokenizer's quoting rules to
     * find where the current word starts, whether it is a command name and
     * what it says with quotes and backslashes removed.
     */
    char word[LINE_MAX];
    int wlen = 0;
    char quote = 0;
    int command = 1;        /* the next word is a command name */
    int redirect = 0;       /* the next word follows < or > */
    int in_word = 0;
    int word_command = 1;   /* the current word is a command name */
    int assignment = 0;     /* the current word looks like NAME=value */

    for (int i = 0; i < l->cursor; i++)
    {
        char c = l->buf[i];

        if (quote)
        {
            if (c == quote)
                quote = 0;
            else if (quote == '"' && c == '\\' && i + 1 < l->cursor)
                word[wlen++] = l->buf[++i];
            else
                word[wlen++] = c;

            continue;
        }

        if (is_space(c) || is_special(c))
        {
            if (in_word)
            {
                /* "NAME=value cmd": the command still comes next. */
                if (word_command && !assignment)
                    command = 0;

                in_word = 0;
            }

            if (c == '>' || c == '<')
                redirect = 1;
            else if (c == '&' && i > 0 && l->buf[i - 1] == '>')
                ;   /* 2>&1 */
            else if (is_special(c))
            {
                command = 1;
                redirect = 0;
            }

            continue;
        }

        if (!in_word)
        {
            in_word = 1;
            wlen = 0;
            word_command = command && !redirect;
            assignment = 0;
            redirect = 0;
        }

        if (c == '\\' && i + 1 < l->cursor)
            word[wlen++] = l->buf[++i];
        else if (c == '\'' || c == '"')
            quote = c;
        else
        {
            if (c == '=' && wlen > 0 && is_name_start(word[0]))
            {
                int ok = 1;

                for (int k = 1; k < wlen; k++)
                    ok &= is_name_char(word[k]);

                assignment = ok;
            }

            word[wlen++] = c;
        }
    }

    if (!in_word)
    {
        wlen = 0;
        word_command = command && !redirect;
    }

    word[wlen] = '\0';

    cand_count = cand_pool_used = cand_truncated = 0;

    const char *prefix = word;
    int variable = 0;

    if (word[0] == '$' && quote != '\'')
    {
        int ok = 1;

        for (int k = 1; k < wlen; k++)
            ok &= is_name_char(word[k]);

        if (!ok)
            return;

        variable = 1;
        prefix = word + 1;
        collect_variables(prefix);
    }
    else if (word_command && !strchr(word, '/'))
        collect_commands(word);
    else
    {
        char *slash = strrchr(word, '/');
        char dir[LINE_MAX];

        if (slash)
        {
            int dlen = (int)(slash - word);

            memcpy(dir, word, (size_t)dlen);
            dir[dlen] = '\0';

            if (dlen == 0)
                strcpy(dir, "/");

            prefix = slash + 1;
        }
        else
            strcpy(dir, ".");

        collect_dir(dir, prefix, 0);
    }

    if (cand_count == 0)
        return;

    cand_sort();

    int plen = (int)strlen(prefix);

    if (cand_count == 1)
    {
        if (!insert_escaped(l, cands[0].name, plen, variable ? 0 : quote))
            return;

        if (cands[0].dir)
            line_insert(l, "/", 1);
        else
        {
            if (quote && !variable)
                line_insert(l, &quote, 1);

            /* Don't double a space that is already there. */
            if (l->cursor == l->len || l->buf[l->cursor] != ' ')
                line_insert(l, " ", 1);
            else
                l->cursor++;
        }

        redraw(l);
        return;
    }

    /* Longest prefix all candidates share. */
    int common = (int)strlen(cands[0].name);

    for (int i = 1; i < cand_count; i++)
    {
        int k = 0;

        while (k < common && cands[i].name[k] == cands[0].name[k])
            k++;

        common = k;
    }

    if (common > plen)
    {
        char part[NAME_MAX + 1];

        memcpy(part, cands[0].name, (size_t)common);
        part[common] = '\0';

        if (insert_escaped(l, part, plen, variable ? 0 : quote))
            redraw(l);

        return;
    }

    list_candidates(l);
}

/* A builtin run by the shell itself: redirections are undone afterwards. */
static int run_builtin_here(const builtin_t *b, command_t *cmd)
{
    int saved[3];

    fflush(stdout);

    for (int fd = 0; fd < 3; fd++)
        saved[fd] = dup(fd);

    int status = 1;

    if (apply_redirections(cmd) == 0)
        status = b->fn(cmd->argc, cmd->argv);

    fflush(stdout);

    for (int fd = 0; fd < 3; fd++)
    {
        if (saved[fd] >= 0)
        {
            dup2(saved[fd], fd);
            close(saved[fd]);
        }
    }

    return status;
}

/* ------------------------------------------------------------------ */
/* Running pipelines                                                   */
/* ------------------------------------------------------------------ */

/* In a forked child: wire up descriptors and become the command. */
static void child_run(command_t *cmd, int in_fd, int out_fd, int close_fd)
{
    if (in_fd >= 0)
    {
        dup2(in_fd, STDIN_FILENO);
        close(in_fd);
    }

    if (out_fd >= 0)
    {
        dup2(out_fd, STDOUT_FILENO);
        close(out_fd);
    }

    if (close_fd >= 0)
        close(close_fd);

    if (apply_redirections(cmd) != 0)
        _exit(1);

    /* "A=1 B=2 cmd": the variables are for this command only (we are its child). */
    int skip = count_assignments(cmd);

    for (int i = 0; i < skip; i++)
        assign(cmd->argv[i]);

    char **argv = cmd->argv + skip;
    int argc = cmd->argc - skip;

    if (argc == 0)
        exit(0);

    const builtin_t *b = find_builtin(argv[0]);

    if (b)
    {
        int status = b->fn(argc, argv);
        exit(status);
    }

    /* kill %n: the job's process group (/bin/kill takes -pgid). */
    if (strcmp(argv[0], "kill") == 0)
    {
        static char groups[MAX_ARGS][16];

        for (int i = 1; i < argc && i < MAX_ARGS; i++)
        {
            if (argv[i][0] != '%')
                continue;

            int j = job_find(2, (char *[]){ "kill", argv[i], 0 }, "kill");

            if (j < 0)
                _exit(1);

            snprintf(groups[i], sizeof(groups[i]), "-%d", jobs[j].pgid);
            argv[i] = groups[i];
        }
    }

    argv[argc] = 0;
    execvp(argv[0], argv);

    if (errno == ENOENT)
        fprintf(stderr, "sh: %s: command not found\n", argv[0]);
    else
        fprintf(stderr, "sh: %s: %s\n", argv[0], strerror(errno));

    _exit(errno == ENOENT ? 127 : 126);
}

static int run_pipeline(pipeline_t *p, int background)
{
    if (p->count == 0)
        return last_status;

    command_t *first = &p->cmds[0];
    int assignments = count_assignments(first);

    /* "NAME=value ..." alone in the foreground sets the shell's own variables. */
    if (p->count == 1 && !background && assignments == first->argc)
    {
        int status = 0;

        for (int i = 0; i < assignments; i++)
            status |= assign(first->argv[i]);

        return status;
    }

    /* A lone builtin in the foreground changes the shell itself (cd, exit). */
    const builtin_t *b = assignments ? 0 : find_builtin(first->argv[0]);

    if (p->count == 1 && b && !background)
        return run_builtin_here(b, first);

    int pids[MAX_PIPE];
    int started = 0;
    int pgid = 0;
    int prev_read = -1;

    fflush(stdout);

    for (int i = 0; i < p->count; i++)
    {
        int fds[2] = { -1, -1 };

        if (i + 1 < p->count && pipe(fds) != 0)
        {
            fprintf(stderr, "sh: cannot create a pipe\n");
            break;
        }

        int pid = fork();

        if (pid < 0)
        {
            fprintf(stderr, "sh: cannot fork (too many processes?)\n");

            if (fds[0] >= 0)
            {
                close(fds[0]);
                close(fds[1]);
            }
            break;
        }

        if (pid == 0)
        {
            /* Join the job's group before exec so Ctrl+C always reaches it. */
            if (interactive)
                setpgid(0, pgid);

            child_run(&p->cmds[i], prev_read, fds[1], fds[0]);
        }

        if (interactive)
        {
            if (pgid == 0)
                pgid = pid;

            setpgid(pid, pgid);
        }

        pids[started++] = pid;

        if (prev_read >= 0)
            close(prev_read);

        if (fds[1] >= 0)
            close(fds[1]);

        prev_read = fds[0];
    }

    if (prev_read >= 0)
        close(prev_read);

    if (started == 0)
        return 1;

    int j = background || interactive ? job_new() : -1;

    if (j >= 0)
    {
        job_t *job = &jobs[j];

        job->pgid = pgid ? pgid : pids[0];
        job->count = job->remaining = started;
        memcpy(job->pids, pids, sizeof(int) * (size_t)started);
        describe(p, job->text, sizeof(job->text));

        if (!background)
            return job_wait(j);

        current_job = j;
        printf("[%d] %d\n", j + 1, job->pgid);
        return 0;
    }

    if (background)
    {
        /* No job slot: the processes still run and are reaped as strays. */
        printf("[?] %d\n", pids[0]);
        return 0;
    }

    /* Not interactive, or no job slot: wait here (a stop is continued). */
    if (interactive)
        tcsetpgrp(pgid);

    int status = 0;

    for (int i = 0; i < started; i++)
    {
        int code = 0;

        while (waitpid(pids[i], &code, interactive ? WUNTRACED : 0) > 0 && WIFSTOPPED(code))
        {
            fprintf(stderr, "sh: no free job slot to stop it in\n");
            kill(pids[i], SIGCONT);
        }

        if (i == started - 1)
            status = WEXITCODE(code);
    }

    if (interactive)
        tcsetpgrp(0);

    return status;
}

/* Runs one command line. Returns the exit code of the last pipeline run. */
static int run_line(const char *line)
{
    if (tokenize(line) != 0)
        return last_status = 2;

    token_type_t connector = T_SEMI;
    int pos = 0;

    while (pos < token_count)
    {
        pipeline_t p;

        if (parse_pipeline(&pos, &p) != 0)
            return last_status = 2;

        token_type_t sep = pos < token_count ? tokens[pos].type : T_SEMI;

        if (pos < token_count)
            pos++;

        if (p.count == 0 && sep != T_SEMI)
        {
            syntax_error("empty command");
            return last_status = 2;
        }

        int run = connector == T_SEMI || connector == T_AMP ||
                  (connector == T_AND && last_status == 0) ||
                  (connector == T_OR && last_status != 0);

        if (run)
        {
            expand_pipeline(&p);
            interrupted = 0;

            if (glob_pipeline(&p) != 0)
                last_status = 1;
            else
                last_status = run_pipeline(&p, sep == T_AMP);

            /* Ctrl+C (or kill) ended a foreground job: drop the rest of the line. */
            if (interrupted && sep != T_AMP)
                break;
        }

        connector = sep;
    }

    return last_status;
}

/* ------------------------------------------------------------------ */
/* Scripts                                                             */
/* ------------------------------------------------------------------ */

/*
 * Runs each line read from fd until its end. prompt: print the prompt
 * before each line (sh -i, e.g. a remote session through telnetd, whose
 * input is a pipe and has no line editing). A '\r' before the '\n' is
 * dropped.
 */
static int run_input(int fd, int prompt)
{
    char line[LINE_MAX];
    char buf[512];
    int len = 0, n = 0, too_long = 0;

    if (prompt)
        print_prompt();

    /* Splits the input into lines; the last one need not end in '\n'. */
    for (int i = 0;; i++)
    {
        if (i == n)
        {
            n = read(fd, buf, sizeof(buf));
            i = 0;
        }

        int end = n <= 0;
        char c = end ? '\n' : buf[i];

        if (c != '\n')
        {
            if (len < LINE_MAX - 1)
                line[len++] = c;
            else
                too_long = 1;
            continue;
        }

        if (len > 0 && line[len - 1] == '\r')
            len--;

        line[len] = '\0';

        if (too_long)
            fprintf(stderr, "sh: line too long, skipped\n");
        else if (len > 0)
            run_line(line);

        len = 0;
        too_long = 0;

        if (end)
            break;

        if (prompt)
        {
            reap_jobs();
            print_prompt();
        }
    }

    if (prompt)
        printf("\n");

    return last_status;
}

static int run_script(const char *path)
{
    int fd = open(path, O_RDONLY);

    if (fd < 0)
    {
        fprintf(stderr, "sh: %s: cannot open\n", path);
        return 127;
    }

    run_input(fd, 0);
    close(fd);

    return last_status;
}

int main(int argc, char **argv)
{
    /* The kernel starts the first shell with an empty environment. */
    setenv("PATH", DEFAULT_PATH, 0);
    setenv("HOME", "/", 0);
    setenv("SHELL", "/bin/sh", 0);

    /* "--" ends the options: glibc's system() and popen() run sh -c -- command. */
    if (argc > 2 && strcmp(argv[1], "-c") == 0)
        return run_line(argc > 3 && strcmp(argv[2], "--") == 0 ? argv[3] : argv[2]);

    /* -i: prompt for lines on standard input even though it is not the console. */
    if (argc == 2 && strcmp(argv[1], "-i") == 0)
        return run_input(STDIN_FILENO, 1);

    if (argc > 1)
        return run_script(argv[1]);

    /* Commands from a pipe or file: no prompt, no job control (the console is not ours). */
    if (!isatty(STDIN_FILENO))
        return run_input(STDIN_FILENO, 0);

    interactive = 1;

    /* The shell leads its own group and takes Ctrl+C as a key while idle. */
    setpgid(0, 0);
    tcsetpgrp(0);

    printf("RoxyOS shell. Type 'help' for commands, 'exit' to leave.\n");

    char line[LINE_MAX];

    for (;;)
    {
        reap_jobs();

        int eof = read_line(line);

        getkey_done();      /* commands get the terminal as it was (lines, echo) */

        if (eof)
            break;

        run_line(line);
    }

    return last_status;
}
