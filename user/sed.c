#include <ctype.h>
#include <limits.h>
#include <regex.h>
#include <sys/stat.h>
#include "util.h"

/*
 * sed [-nEsz] [-i[suffix]] script [file...]
 * sed [-nEsz] [-i[suffix]] [-e script]... [-f file]... [file...]
 * Runs the script for each line of the input: it is taken into the pattern
 * space, the commands whose addresses fit change it, and it is printed.
 *   -n  not printed, only by p and the like    -E (-r)  extended expressions
 *   -s  each file has its own line numbers and last line
 *   -i  each file is replaced by the output (kept as file + suffix); implies -s
 *   -z  lines end in NUL, not '\n'
 *
 * Addresses: n  $  /re/  \cREc (any c)  first~step  and ranges a,b  a,+n
 * a,~n  0,/re/; a ! after them turns them round. /re/I ignores case, M lets
 * ^ and $ match at the lines inside. An empty // is the last one used.
 * Commands:
 *   s/re/new/flags   g all, n the nth, p print, i or I, m or M, w file;
 *                    new: & \1-\9 \n, \U \L \u \l \E change case
 *   y/abc/xyz/   d D   p P   n N   g G h H x   = l   q Q [exit code]
 *   a i c text   r file   w file   b t T label   : label   { }   # comment
 */

typedef struct
{
    char *s;
    size_t len, room;
} buf_t;

typedef struct
{
    enum { NO_ADDRESS, LINE, LAST, REGEX, STEP, PLUS, MULTIPLE, ZERO } kind;
    unsigned long n, step;
    regex_t *re;                /* NULL: the last one used */
} address_t;

typedef struct output
{
    char *name;
    FILE *f;
    int no_newline;             /* the last line had none: it comes before the next */
    struct output *next;
} output_t;

typedef struct
{
    address_t from, to;
    int negate;
    int in_range;
    unsigned long range_end;    /* the line it ends with, if known when it begins */
    int name;                   /* the command's letter */
    char *text;                 /* a i c: text; r: file; b t T : label */
    size_t text_len;
    long target;                /* b t T {: the command to go to; q Q l: the number */
    regex_t *re;                /* s */
    int global, print;
    unsigned long nth;
    output_t *out;              /* w, s///w */
    unsigned char *map;         /* y */
} command_t;

static command_t *commands;
static size_t ncommands, room_commands;
static output_t *outputs, *standard_output, *current;
static int no_print, extended, separate, in_place;
static const char *backup = "";
static char newline = '\n';
static long line_length = 70;

/* ---- Buffers ------------------------------------------------------ */

static void buf_room(buf_t *b, size_t more)
{
    if (b->len + more + 1 > b->room)
    {
        b->room = (b->len + more + 1) * 2 + 64;
        b->s = xrealloc(b->s, b->room);
    }
}

static void buf_add(buf_t *b, const char *s, size_t len)
{
    buf_room(b, len);

    if (len)
        memcpy(b->s + b->len, s, len);

    b->len += len;
    b->s[b->len] = '\0';
}

static void buf_char(buf_t *b, int c)
{
    char ch = (char)c;

    buf_add(b, &ch, 1);
}

static void buf_clear(buf_t *b)
{
    b->len = 0;
    buf_add(b, "", 0);
}

/* ------------------------------------------------------------------ */
/* Reading the script                                                  */
/* ------------------------------------------------------------------ */

static buf_t script;
static const char *in;          /* what is left of it */

static void bad_script(const char *what)
{
    unsigned long line = 1;

    for (const char *p = script.s; p < in && *p; p++)
        line += *p == '\n';

    fprintf(stderr, "sed: script line %lu: %s\n", line, what);
    exit(1);
}

static void skip_spaces(int newlines)
{
    while (*in && isspace((unsigned char)*in) && (newlines || *in != '\n'))
        in++;
}

/* \a \f \n \r \t \v, \dNNN \oNNN \xHH: the character, or -1 if c after the '\' is none. *s is at c. */
static int escape(const char **s)
{
    static const char letters[] = "afnrtv", values[] = "\a\f\n\r\t\v";
    const char *p = *s, *letter = *p ? strchr(letters, *p) : NULL;
    int base = *p == 'd' ? 10 : *p == 'o' ? 8 : *p == 'x' ? 16 : 0, value = 0, digits = 0;

    if (letter)
    {
        (*s)++;
        return (unsigned char)values[letter - letters];
    }

    for (p++; base && digits < (base == 16 ? 2 : 3) && isxdigit((unsigned char)*p); p++, digits++)
    {
        int d = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;

        if (d >= base)
            break;

        value = value * base + d;
    }

    if (!digits)
        return -1;

    *s = p;
    return value & 0xFF;
}

/*
 * What is between here and the next end character (which is passed), for
 * s, y and addresses. "\end" becomes the plain character; other escapes stay.
 */
static char *delimited(int end, int regex, const char *what)
{
    buf_t b = { 0, 0, 0 };
    int bracket = 0;

    buf_clear(&b);

    for (; ; in++)
    {
        if (!*in || (*in == '\n' && regex))
            bad_script(what);

        if (*in == end && !bracket)
            break;

        if (*in == '\\' && !bracket)
        {
            in++;

            if (!*in)
                bad_script(what);

            /* An s,a\,b,: but \n stays a newline even in snanbn. */
            if (*in == end && end != 'n')
            {
                /* s|a\|b|: a character that is special after a '\' is meant plainly. */
                buf_char(&b, *in);
                continue;
            }

            buf_char(&b, '\\');
        }
        else if (regex && *in == '[' && !bracket)
        {
            /* In [ ] the end character is one like any other, and ']' may come first. */
            const char *p = in + 1;

            p += *p == '^';
            p += *p == ']';

            while (*p && *p != ']' && *p != '\n')
            {
                const char *close = *p == '[' && p[1] && strchr(".:=", p[1]) ? strchr(p + 2, p[1]) : NULL;

                p = close && close[1] == ']' ? close + 2 : p + 1;
            }

            if (*p == ']')
            {
                buf_add(&b, in, (size_t)(p - in));
                in = p;
            }
        }

        buf_char(&b, *in);
    }

    in++;
    return b.s;
}

static regex_t *compile(const char *pattern, int flags)
{
    if (!*pattern)
        return NULL;

    /* \n, \t ... are sed's: the library does not know them. */
    buf_t b = { 0, 0, 0 };

    for (const char *p = pattern; *p; )
    {
        const char *q = p + 1;
        int c;

        if (*p != '\\')
        {
            buf_char(&b, *p++);
        }
        else if ((c = escape(&q)) > 0)
        {
            /* \x5e is a plain ^ */
            if (*p == '\\' && strchr("dox", p[1]) && strchr("^$.*[]\\", c))
                buf_char(&b, '\\');

            buf_char(&b, c);
            p = q;
        }
        else
        {
            buf_char(&b, *p++);

            if (*p)
                buf_char(&b, *p++);
        }
    }

    regex_t *re = xrealloc(NULL, sizeof(*re));
    int e = regcomp(re, b.s, flags | (extended ? REG_EXTENDED : 0));

    if (e)
    {
        char message[80];

        regerror(e, re, message, sizeof(message));
        fprintf(stderr, "sed: %s: %s\n", pattern, message);
        exit(1);
    }

    free(b.s);
    return re;
}

static unsigned long script_number(void)
{
    char *end;
    unsigned long n = strtoul(in, &end, 10);

    in = end;
    return n;
}

/* Returns 0 if there is none here. */
static int parse_address(address_t *a, int second)
{
    a->kind = NO_ADDRESS;

    if (isdigit((unsigned char)*in))
    {
        a->n = script_number();
        a->kind = LINE;
        skip_spaces(0);

        if (*in == '~' && !second)
        {
            in++;
            skip_spaces(0);
            a->step = script_number();
            a->kind = STEP;
        }
        else if (a->n == 0 && !second)
        {
            a->kind = ZERO;
        }
    }
    else if (*in == '$')
    {
        in++;
        a->kind = LAST;
    }
    else if (second && (*in == '+' || *in == '~'))
    {
        a->kind = *in++ == '+' ? PLUS : MULTIPLE;

        if (!isdigit((unsigned char)*in))
            bad_script("a number must follow + or ~");

        a->n = script_number();
    }
    else if (*in == '/' || *in == '\\')
    {
        int end = *in++, flags = 0;

        if (end == '\\')
            end = *in ? *in++ : '\n';

        if (end == '\n' || end == '\\')
            bad_script("bad character around a regular expression");

        char *pattern = delimited(end, 1, "an address is not ended");

        for (; *in == 'I' || *in == 'M'; in++)
            flags |= *in == 'I' ? REG_ICASE : REG_NEWLINE;

        a->re = compile(pattern, flags);
        a->kind = REGEX;
        free(pattern);
    }

    return a->kind != NO_ADDRESS;
}

/* The rest of the line (for file names). */
static char *rest_of_line(void)
{
    buf_t b = { 0, 0, 0 };
    size_t len = strcspn(in, "\n");

    skip_spaces(0);
    len = strcspn(in, "\n");
    buf_add(&b, in, len);
    in += len;
    return b.s;
}

static output_t *open_output(char *name)
{
    if (!*name)
        bad_script("a file name is missing");

    if (strcmp(name, "/dev/stdout") == 0)
        return standard_output;

    for (output_t *o = outputs; o; o = o->next)
    {
        if (strcmp(o->name, name) == 0)
            return o;
    }

    output_t *o = xrealloc(NULL, sizeof(*o));

    o->name = name;
    o->no_newline = 0;
    o->f = strcmp(name, "/dev/stderr") == 0 ? stderr : fopen(name, "w");
    o->next = outputs;
    outputs = o;

    if (!o->f)
        fatal(4, name);

    return o;
}

/* The text of a, i and c: "a\", newline, lines (all but the last end in '\'), or "a text". */
static void parse_text(command_t *c)
{
    buf_t b = { 0, 0, 0 };

    skip_spaces(0);

    if (!*in)
        bad_script("a, i and c need text");

    if (*in == '\\')
    {
        const char *p = in + 1;

        while (*p == ' ' || *p == '\t')
            p++;

        /* "a\text": the '\' keeps the blanks after it. */
        in = *p == '\n' ? p + 1 : in + 1;
    }

    buf_clear(&b);

    for (; *in && *in != '\n'; in++)
    {
        if (*in == '\\')
        {
            in++;

            if (!*in)
                break;

            if (*in == 't')
            {
                buf_char(&b, '\t');
                continue;
            }
        }

        buf_char(&b, *in);
    }

    buf_char(&b, '\n');
    c->text = b.s;
    c->text_len = b.len;
}

static void parse_substitute(command_t *c)
{
    int end = *in, flags = 0;

    if (!end || end == '\n' || end == '\\')
        bad_script("bad character after s");

    in++;

    char *pattern = delimited(end, 1, "s is not ended");

    c->text = delimited(end, 0, "s is not ended");

    for (;; in++)
    {
        if (*in == 'g')
        {
            c->global = 1;
        }
        else if (*in == 'p')
        {
            c->print = 1;
        }
        else if (*in == 'i' || *in == 'I')
        {
            flags |= REG_ICASE;
        }
        else if (*in == 'm' || *in == 'M')
        {
            flags |= REG_NEWLINE;
        }
        else if (isdigit((unsigned char)*in))
        {
            c->nth = script_number();
            in--;

            if (c->nth == 0)
                bad_script("s///0 is no match");
        }
        else
        {
            break;
        }
    }

    if (*in == 'w')
    {
        in++;
        c->out = open_output(rest_of_line());
    }

    c->re = compile(pattern, flags);

    /* The highest group that is used must be there. */
    for (const char *p = c->text; *p && p[1]; p++)
    {
        if (*p != '\\')
            continue;

        p++;

        if (c->re && isdigit((unsigned char)*p) && (size_t)(*p - '0') > c->re->re_nsub)
            bad_script("the new text of s uses a group that is not in the expression");
    }

    free(pattern);
}

/* The next character of a y string. */
static int map_char(const char **p)
{
    int c = (unsigned char)*(*p)++;

    if (c != '\\')
        return c;

    if (**p == '\\')
        return (unsigned char)*(*p)++;

    int e = escape(p);

    if (e < 0)
        bad_script("unknown escape in y");

    return e;
}

static void parse_map(command_t *c)
{
    int end = *in;

    if (!end || end == '\n' || end == '\\')
        bad_script("bad character after y");

    in++;

    char *from = delimited(end, 0, "y is not ended"), *to = delimited(end, 0, "y is not ended");
    const char *p = from, *q = to;

    c->map = xrealloc(NULL, 256);

    for (int i = 0; i < 256; i++)
        c->map[i] = (unsigned char)i;

    while (*p && *q)
    {
        int ch = map_char(&p);

        c->map[ch] = (unsigned char)map_char(&q);
    }

    if (*p || *q)
        bad_script("the strings of y are not of the same length");

    free(from);
    free(to);
}

static char *parse_label(int semicolon_ends)
{
    buf_t b = { 0, 0, 0 };

    skip_spaces(0);

    size_t len = strcspn(in, semicolon_ends ? "\n;}" : "\n;");

    while (len > 0 && isspace((unsigned char)in[len - 1]))
        len--;

    buf_add(&b, in, len);
    in += len;
    return b.s;
}

static long find_label(const char *name)
{
    for (size_t i = 0; i < ncommands; i++)
    {
        if (commands[i].name == ':' && strcmp(commands[i].text, name) == 0)
            return (long)i;
    }

    return -1;
}

static void parse_script(void)
{
    long *open = NULL;
    size_t depth = 0;

    in = script.s;

    /* "#n" as the first line is -n. */
    if (strncmp(in, "#n\n", 3) == 0 || strcmp(in, "#n") == 0)
        no_print = 1;

    for (;;)
    {
        while (*in == ';' || isspace((unsigned char)*in))
            in++;

        if (!*in)
            break;

        if (ncommands == room_commands)
        {
            room_commands = room_commands ? room_commands * 2 : 16;
            commands = xrealloc(commands, room_commands * sizeof(*commands));
        }

        command_t *c = &commands[ncommands];

        memset(c, 0, sizeof(*c));

        if (parse_address(&c->from, 0))
        {
            skip_spaces(0);

            if (*in == ',')
            {
                in++;
                skip_spaces(0);

                if (!parse_address(&c->to, 1))
                    bad_script("no address after ,");
            }

            if (c->from.kind == ZERO && c->to.kind != REGEX)
                bad_script("line 0 is only for 0,/re/");

            skip_spaces(0);
        }

        /* 0,/re/ is in the range from the beginning. */
        c->in_range = c->from.kind == ZERO;

        for (; *in == '!' || *in == ' '; in++)
            c->negate |= *in == '!';

        c->name = *in;

        if (!*in)
            bad_script("a command is missing");

        in++;

        switch (c->name)
        {
            case '#':
                if (c->from.kind)
                    bad_script("a comment takes no address");

                in += strcspn(in, "\n");
                continue;

            case '{':
                open = xrealloc(open, (depth + 1) * sizeof(*open));
                open[depth++] = (long)ncommands++;
                continue;

            case '}':
                if (!depth)
                    bad_script("} without {");
                if (c->from.kind)
                    bad_script("} takes no address");

                commands[open[--depth]].target = (long)ncommands;
                break;

            case 'a':
            case 'i':
            case 'c':
                parse_text(c);
                ncommands++;
                continue;

            case ':':
                if (c->from.kind)
                    bad_script(": takes no address");

                c->text = parse_label(0);

                if (!*c->text)
                    bad_script(": needs a label");
                if (find_label(c->text) >= 0)
                    bad_script("a label is there twice");
                break;

            case 'b':
            case 't':
            case 'T':
                c->text = parse_label(1);
                break;

            case 'r':
                c->text = rest_of_line();

                if (!*c->text)
                    bad_script("a file name is missing");
                break;

            case 'w':
                c->out = open_output(rest_of_line());
                break;

            case 's': parse_substitute(c); break;
            case 'y': parse_map(c); break;

            case 'q':
            case 'Q':
                if (c->to.kind)
                    bad_script("q takes one address at most");
                /* fall through */
            case 'l':
            case 'L':
                skip_spaces(0);
                c->target = isdigit((unsigned char)*in) ? (long)script_number() : -1;
                break;

            case '=': case 'd': case 'D': case 'g': case 'G': case 'h': case 'H':
            case 'n': case 'N': case 'p': case 'P': case 'x':
                break;

            default:
                bad_script("unknown command");
        }

        ncommands++;
        skip_spaces(0);

        if (*in && *in != '\n' && *in != ';' && *in != '}' && *in != '#')
            bad_script("extra characters after a command");
    }

    if (depth)
        bad_script("{ without }");

    for (size_t i = 0; i < ncommands; i++)
    {
        command_t *c = &commands[i];

        if (!strchr("btT", c->name))
            continue;

        c->target = *c->text ? find_label(c->text) : (long)ncommands;

        if (c->target < 0)
        {
            fprintf(stderr, "sed: no label %s\n", c->text);
            exit(1);
        }
    }

    free(open);
}

/* ------------------------------------------------------------------ */
/* Input and output                                                    */
/* ------------------------------------------------------------------ */

static char **files;            /* what is left of the arguments */
static FILE *input;
static const char *input_name;
static char *temporary;         /* -i: where the output goes until the file is done */
static buf_t ahead;             /* the next line of input, if have_ahead */
static int have_ahead, ahead_no_newline;
static int line_no_newline;     /* the pattern space came from a last line without one */
static int hold_no_newline;     /* and the hold space */
static unsigned long line_number;
static int status;

static void put(output_t *o, const char *s, size_t len)
{
    if (o->no_newline)
        putc(newline, o->f);

    o->no_newline = 0;
    fwrite(s, 1, len, o->f);
}

/* A line; if the input's last line had no newline, neither has this. */
static void put_line(output_t *o, const char *s, size_t len)
{
    put(o, s, len);

    if (line_no_newline)
        o->no_newline = 1;
    else
        putc(newline, o->f);

    if (o->f != stdout && o != current)
        fflush(o->f);
}

/* -i: the new file takes the place of the old one. */
static void finish_file(void)
{
    if (input && input != stdin)
        fclose(input);

    input = NULL;

    if (!temporary)
        return;

    if (ferror(current->f) | fclose(current->f))
        fatal(4, temporary);

    if (*backup)
    {
        /* A '*' in the suffix stands for the name. */
        size_t len = strlen(input_name);
        char *old = xrealloc(NULL, len + strlen(backup) + 1);

        strcpy(old, input_name);
        strcpy(old + len, backup);

        if (rename(input_name, old) != 0)
            fatal(4, old);

        free(old);
    }

    if (rename(temporary, input_name) != 0)
        fatal(4, input_name);

    free(temporary);
    temporary = NULL;
    current = standard_output;
}

/* Opens the next file. Returns 0 if there is no more. */
static int next_file(void)
{
    static output_t replaced;

    while (*files)
    {
        const char *path = *files++;
        struct stat st;

        input_name = path;

        if (!in_place)
        {
            input = open_input(path);

            /* A directory opens, but cannot be read. */
            if (input && input != stdin && fstat(fileno(input), &st) == 0 && S_ISDIR(st.st_mode))
            {
                fclose(input);
                errno = EISDIR;
                complain(path);
                input = NULL;
            }
        }
        else if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
        {
            if (stat(path, &st) == 0)
                errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;

            complain(path);
        }
        else
        {
            input = open_input(path);
        }

        if (!input)
        {
            status = 2;
            continue;
        }

        if (separate)
            line_number = 0;

        for (size_t i = 0; separate && i < ncommands; i++)
            commands[i].in_range = commands[i].from.kind == ZERO;

        if (in_place)
        {
            const char *slash = strrchr(path, '/');
            size_t dir = slash ? (size_t)(slash - path) + 1 : 0;

            temporary = xrealloc(NULL, dir + 32);
            memcpy(temporary, path, dir);
            sprintf(temporary + dir, ".sed%d", (int)getpid());

            replaced.f = fopen(temporary, "w");
            replaced.no_newline = 0;
            current = &replaced;

            if (!replaced.f)
                fatal(4, temporary);
        }

        return 1;
    }

    return 0;
}

/* Reads a line into ahead, going on to the next file (not with -s). Returns 0 if there is none. */
static int look_ahead(void)
{
    static char *line;
    static size_t room;

    while (!have_ahead)
    {
        if (!input)
        {
            if (!next_file())
                return 0;
        }

        long n = getdelim(&line, &room, newline, input);

        if (n < 0)
        {
            if (ferror(input))
            {
                complain(input_name);
                status = 2;
            }

            /* With -s the file is still the current one until its last line is done. */
            if (separate && line_number > 0)
                return 0;

            finish_file();
            continue;
        }

        ahead_no_newline = line[n - 1] != newline;
        ahead.len = 0;
        buf_add(&ahead, line, (size_t)n - !ahead_no_newline);
        have_ahead = 1;
    }

    return 1;
}

/* ------------------------------------------------------------------ */
/* Running it                                                          */
/* ------------------------------------------------------------------ */

static buf_t pattern, hold;
static regex_t *last_regex;
static int replaced_any;                    /* for t and T */
static command_t **queue;                   /* a and r: done when the line is */
static size_t nqueue, room_queue;

/* Takes the next line; append: after a newline, to what is there. Returns 0 at the end. */
static int read_line(int append)
{
    if (!look_ahead())
        return 0;

    if (append)
        buf_char(&pattern, newline);
    else
        pattern.len = 0;

    buf_add(&pattern, ahead.s, ahead.len);
    line_no_newline = ahead_no_newline;
    have_ahead = 0;
    line_number++;
    return 1;
}

static int is_last_line(void)
{
    return !look_ahead();
}

static int match(regex_t *re, size_t from, regmatch_t *m, size_t nm)
{
    if (re)
        last_regex = re;
    else if (!last_regex)
        fatal(1, "no regular expression before //");

    m[0].rm_so = (regoff_t)from;
    m[0].rm_eo = (regoff_t)pattern.len;

    int e = regexec(last_regex, pattern.s, nm, m, REG_STARTEND | (from ? REG_NOTBOL : 0));

    if (e && e != REG_NOMATCH)
    {
        fprintf(stderr, "sed: line too long for a pattern with back-references\n");
        exit(4);
    }

    return !e;
}

static int address_fits(const address_t *a)
{
    regmatch_t m[1];

    switch (a->kind)
    {
        case LINE:  return line_number == a->n;
        case LAST:  return is_last_line();
        case REGEX: return match(a->re, 0, m, 1);
        case STEP:
            return a->step == 0 ? line_number == a->n : line_number >= a->n && (line_number - a->n) % a->step == 0;
        default:    return 0;
    }
}

static int selected(command_t *c)
{
    if (c->from.kind == NO_ADDRESS)
        return 1;

    if (c->to.kind == NO_ADDRESS)
        return address_fits(&c->from);

    if (!c->in_range)
    {
        if (!address_fits(&c->from))
            return 0;

        /* The end is looked for from the next line on. */
        switch (c->to.kind)
        {
            case LINE:     c->range_end = c->to.n; break;
            case PLUS:     c->range_end = line_number + c->to.n; break;
            case MULTIPLE: c->range_end = c->to.n ? (line_number + c->to.n - 1) / c->to.n * c->to.n : line_number; break;
            default:       c->in_range = 1; return 1;
        }

        c->in_range = line_number < c->range_end;
        return 1;
    }

    switch (c->to.kind)
    {
        case REGEX:
        case LAST:
            c->in_range = !address_fits(&c->to);
            return 1;

        default:
            c->in_range = line_number < c->range_end;

            /* n or N may have gone past the end: then this line is not in it, but may begin another. */
            if (line_number > c->range_end)
                return c->from.kind == LINE ? 0 : selected(c);

            return 1;
    }
}

/* Appends s with the case that \U \L \u \l ask for. */
static void add_cased(buf_t *b, const char *s, size_t len, int all, int *one)
{
    for (size_t i = 0; i < len; i++)
    {
        int c = (unsigned char)s[i], how = *one ? *one : all;

        buf_char(b, how == 'U' || how == 'u' ? toupper(c) : how == 'L' || how == 'l' ? tolower(c) : c);
        *one = 0;
    }
}

static void add_replacement(buf_t *b, const char *r, const regmatch_t *m)
{
    int all = 0, one = 0;

    while (*r)
    {
        int group = -1;

        if (*r == '&')
        {
            group = 0;
            r++;
        }
        else if (*r == '\\' && r[1])
        {
            r++;

            if (isdigit((unsigned char)*r))
            {
                group = *r++ - '0';
            }
            else if (strchr("ULE", *r))
            {
                all = *r == 'E' ? 0 : *r;
                one = 0;
                r++;
                continue;
            }
            else if (*r == 'u' || *r == 'l')
            {
                one = *r++;
                continue;
            }
            else
            {
                int c = escape(&r);
                char ch = (char)(c >= 0 ? c : *r++);

                add_cased(b, &ch, 1, all, &one);
                continue;
            }
        }
        else
        {
            add_cased(b, r++, 1, all, &one);
            continue;
        }

        if (group < 10 && m[group].rm_so >= 0)
            add_cased(b, pattern.s + m[group].rm_so, (size_t)(m[group].rm_eo - m[group].rm_so), all, &one);
    }
}

static void substitute(command_t *c)
{
    static buf_t result;
    regmatch_t m[10];
    size_t at = 0, copied = 0;
    regoff_t last_end = -1;
    unsigned long count = 0;
    int changed = 0;

    result.len = 0;

    while (at <= pattern.len && match(c->re, at, m, 10))
    {
        size_t start = (size_t)m[0].rm_so, end = (size_t)m[0].rm_eo;

        /* An empty match right after the last one is none. */
        if (start == end && m[0].rm_so == last_end)
        {
            at = end + 1;
            continue;
        }

        last_end = m[0].rm_eo;
        count++;

        if (count >= (c->nth ? c->nth : 1))
        {
            buf_add(&result, pattern.s + copied, start - copied);
            add_replacement(&result, c->text, m);
            copied = end;
            changed = 1;

            if (!c->global)
                break;
        }

        at = start == end ? end + 1 : end;
    }

    if (!changed)
        return;

    buf_add(&result, pattern.s + copied, pattern.len - copied);

    buf_t t = pattern;

    pattern = result;
    result = t;
    replaced_any = 1;

    if (c->print)
        put_line(current, pattern.s, pattern.len);

    if (c->out)
        put_line(c->out == standard_output ? current : c->out, pattern.s, pattern.len);
}

/* l: the pattern space with nothing invisible in it. */
static void list_line(long width)
{
    static const char codes[] = "\\\a\b\f\n\r\t\v", names[] = "\\abfnrtv";
    long column = 0;

    for (size_t i = 0; i < pattern.len; i++)
    {
        int c = (unsigned char)pattern.s[i];
        const char *code = c ? strchr(codes, c) : NULL;
        char out[8];

        if (code)
            sprintf(out, "\\%c", names[code - codes]);
        else if (isprint(c))
            sprintf(out, "%c", c);
        else
            sprintf(out, "\\%03o", c);

        if (width > 1 && column + (long)strlen(out) > width - 1)
        {
            put(current, "\\\n", 2);
            column = 0;
        }

        put(current, out, strlen(out));
        column += (long)strlen(out);
    }

    put(current, "$\n", 2);
}

/* What a and r put after the line. */
static void flush_queue(void)
{
    if (nqueue)
        put(current, "", 0);        /* ends a last line without a newline, as GNU's does */

    for (size_t i = 0; i < nqueue; i++)
    {
        const command_t *c = queue[i];

        if (c->name == 'a')
        {
            put(current, c->text, c->text_len);
            continue;
        }

        char buf[1024];
        size_t n;
        FILE *f = strcmp(c->text, "/dev/stdin") == 0 ? stdin : fopen(c->text, "r");

        /* A file that is not there is not an error (POSIX). */
        while (f && (n = fread(buf, 1, sizeof(buf), f)) > 0)
            put(current, buf, n);

        if (f && f != stdin)
            fclose(f);
    }

    nqueue = 0;
}

/* The end of a cycle: the pattern space, unless -n, then what waits. */
static void end_cycle(int print)
{
    if (print && !no_print)
        put_line(current, pattern.s, pattern.len);

    flush_queue();
}

/*
 * Runs the commands on the pattern space. Returns 1 to go on with the next
 * line, 2 to go on with what D has left, 0 to end sed (*code).
 */
static int run_commands(int *code)
{
    for (size_t pc = 0; pc < ncommands; pc++)
    {
        command_t *c = &commands[pc];
        char *line_end;

        if (c->name == ':' || c->name == '}')
            continue;

        if (selected(c) == c->negate)
        {
            if (c->name == '{')
                pc = (size_t)c->target;

            continue;
        }

        switch (c->name)
        {
            case '{': break;

            case '=':
            {
                char number[24];

                put(current, number, (size_t)sprintf(number, "%lu\n", line_number));
                break;
            }

            case 'a':
            case 'r':
                if (nqueue == room_queue)
                {
                    room_queue = room_queue ? room_queue * 2 : 8;
                    queue = xrealloc(queue, room_queue * sizeof(*queue));
                }

                queue[nqueue++] = c;
                break;

            case 'i': put(current, c->text, c->text_len); break;

            case 'c':
                /* Once for a range, at its end. */
                if (c->to.kind == NO_ADDRESS || !c->in_range || c->negate)
                    put(current, c->text, c->text_len);

                end_cycle(0);
                return 1;

            case 'b': pc = (size_t)c->target - (c->target == (long)ncommands); break;

            case 't':
            case 'T':
                if (replaced_any == (c->name == 't'))
                    pc = (size_t)c->target - (c->target == (long)ncommands);

                replaced_any = 0;
                break;

            case 'd':
                end_cycle(0);
                return 1;

            case 'D':
                line_end = memchr(pattern.s, newline, pattern.len);
                end_cycle(0);

                if (!line_end)
                    return 1;

                pattern.len -= (size_t)(line_end + 1 - pattern.s);
                memmove(pattern.s, line_end + 1, pattern.len + 1);
                return 2;

            case 'g':
                pattern.len = 0;
                buf_add(&pattern, hold.s, hold.len);
                line_no_newline = hold_no_newline;
                break;

            case 'G':
                buf_char(&pattern, newline);
                buf_add(&pattern, hold.s, hold.len);
                line_no_newline = hold_no_newline;
                break;

            case 'h':
                hold.len = 0;
                buf_add(&hold, pattern.s, pattern.len);
                hold_no_newline = line_no_newline;
                break;

            case 'H':
                buf_char(&hold, newline);
                buf_add(&hold, pattern.s, pattern.len);
                hold_no_newline = line_no_newline;
                break;

            case 'x':
            {
                buf_t t = pattern;
                int no_newline = line_no_newline;

                pattern = hold;
                hold = t;
                line_no_newline = hold_no_newline;
                hold_no_newline = no_newline;
                break;
            }

            case 'l': list_line(c->target >= 0 ? c->target : line_length); break;

            case 'n':
                /* Without a next line sed ends here (and prints, as GNU's does). */
                if (is_last_line())
                {
                    end_cycle(1);
                    return !separate || !*files ? 0 : 1;
                }

                end_cycle(1);
                read_line(0);
                break;

            case 'N':
                if (is_last_line())
                {
                    end_cycle(1);
                    return !separate || !*files ? 0 : 1;
                }

                flush_queue();
                read_line(1);
                break;

            case 'p': put_line(current, pattern.s, pattern.len); break;

            case 'P':
                line_end = memchr(pattern.s, newline, pattern.len);

                if (line_end)
                {
                    put(current, pattern.s, (size_t)(line_end - pattern.s));
                    putc(newline, current->f);
                }
                else
                {
                    put_line(current, pattern.s, pattern.len);
                }
                break;

            case 'q':
                end_cycle(1);
                put(current, "", 0);
                /* fall through */
            case 'Q':
                *code = c->target >= 0 ? (int)c->target : 0;
                return 0;

            case 's': substitute(c); break;
            case 'w': put_line(c->out == standard_output ? current : c->out, pattern.s, pattern.len); break;

            case 'y':
                for (size_t i = 0; i < pattern.len; i++)
                    pattern.s[i] = (char)c->map[(unsigned char)pattern.s[i]];
                break;
        }
    }

    end_cycle(1);
    return 1;
}

static void add_script(const char *s, size_t len)
{
    if (script.len)
        buf_char(&script, '\n');

    buf_add(&script, s, len);
}

static void add_script_file(const char *path)
{
    FILE *f = open_input(path);
    char *text = NULL;
    size_t room = 0;
    buf_t b = { 0, 0, 0 };
    long n;

    if (!f)
        exit(1);

    buf_clear(&b);

    while ((n = getline(&text, &room, f)) >= 0)
        buf_add(&b, text, (size_t)n);

    if (close_input(f, path))
        exit(1);

    if (b.len && b.s[b.len - 1] == '\n')
        b.len--;

    add_script(b.s, b.len);
    free(b.s);
    free(text);
}

int main(int argc, char **argv)
{
    static char *standard_input[] = { "-", NULL };
    static output_t out;
    int have_script = 0, code = 0, c, next = 1;

    start("sed");
    out.name = "-";
    out.f = stdout;
    standard_output = current = &out;

    /* -i takes its suffix only in the same word: getopt cannot say that. */
    for (int i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++)
    {
        char *p = argv[i] + 1 + strspn(argv[i] + 1, "nErsz");

        if (strcmp(argv[i], "--") == 0)
            break;

        if (*p == 'i')
        {
            in_place = separate = 1;
            backup = xstrdup(p + 1);
            *p = '\0';

            if (p == argv[i] + 1)
                strcpy(argv[i], "-s");
        }
        else if (*p && strchr("efl", *p) && !p[1])
        {
            i++;
        }
    }

    buf_clear(&script);

    while ((c = getopt(argc, argv, "nErsze:f:l:")) != -1)
    {
        switch (c)
        {
            case 'n': no_print = 1; break;
            case 'E':
            case 'r': extended = 1; break;
            case 's': separate = 1; break;
            case 'z': newline = '\0'; break;
            case 'l': line_length = number_arg(optarg, LONG_MAX); break;
            case 'e': add_script(optarg, strlen(optarg)); have_script = 1; break;
            case 'f': add_script_file(optarg); have_script = 1; break;
            default:  goto usage;
        }
    }

    if (!have_script)
    {
        if (optind >= argc)
            goto usage;

        add_script(argv[optind], strlen(argv[optind]));
        optind++;
    }

    parse_script();

    if (in_place && optind >= argc)
    {
        fprintf(stderr, "sed: -i needs files\n");
        return 1;
    }

    files = optind < argc ? argv + optind : standard_input;
    buf_clear(&pattern);
    buf_clear(&hold);

    while (next)
    {
        if (next == 1)
        {
            /* With -s the end of a file is not the end. */
            if (!read_line(0))
            {
                if (!separate || !input)
                    break;

                finish_file();
                line_number = 0;
                continue;
            }

            replaced_any = 0;
        }

        next = run_commands(&code);
    }

    finish_file();

    for (output_t *o = outputs; o; o = o->next)
    {
        if (o->f != stderr && fclose(o->f) != 0)
        {
            complain(o->name);
            status = 4;
        }
    }

    c = finish(0) ? 4 : status;
    return code ? code : c;

usage:
    fprintf(stderr, "Usage: sed [-nEsz] [-i[suffix]] script [file...]\n"
                    "       sed [-nEsz] [-i[suffix]] [-e script]... [-f file]... [file...]\n");
    return 1;
}
