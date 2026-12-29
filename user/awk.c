#include <setjmp.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

#include "awk_parse.h"

/*
 * awk [-F fs] [-v name=value]... 'program' [file | name=value]...
 * awk [-F fs] [-v name=value]... -f progfile... [file | name=value]...
 *
 * The POSIX language, with these of gawk's: func, **, nextfile, "delete a",
 * length(a), \y, RS as a regular expression, match(s, re, a), gensub(),
 * systime(), strftime(), mktime(), strtonum(), and() or() xor() compl()
 * lshift() rshift(). Characters are bytes. for (k in a) goes in the order
 * the elements were made.
 */

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

static cell_t *v_nr, *v_fnr, *v_fs, *v_rs, *v_ofs, *v_ors, *v_subsep, *v_convfmt, *v_ofmt, *v_filename, *v_rstart,
              *v_rlength, *v_argc, *v_argv;

/* The locals of the running function */
typedef struct frame
{
    struct frame *up;
    int count;
    cell_t *cells;
} frame_t;

static frame_t *frame;

static const char *stack_base;

/* C code calls itself for each step down in the program: stop before the stack is full. */
static void check_stack(void)
{
    char here;
    long used = (long)(stack_base - &here);

    if (used > 7 * 1024 * 1024 || used < -7 * 1024 * 1024)
        die("functions nested too deeply");
}

static cell_t *node_cell(const node_t *n)
{
    return n->kind == N_LOCAL ? &frame->cells[n->index] : &n->global->cell;
}

static const char *node_name(const node_t *n)
{
    return n->kind == N_GLOBAL ? n->global->name : "a parameter";
}

/* The cell's array; an unused variable becomes one. NULL if it is a value */
static array_t *cell_array(cell_t *c)
{
    switch (c->kind)
    {
        case C_ARRAY:
            return c->array;

        case C_REF:
            c->array = cell_array(c->ref);

            if (c->array)
                c->kind = C_ARRAY;

            return c->array;

        case C_UNSET:
            c->array = xrealloc(NULL, sizeof(array_t));
            memset(c->array, 0, sizeof(array_t));
            c->owned = 1;
            c->kind = C_ARRAY;
            return c->array;

        default:
            return NULL;
    }
}

static array_t *node_array(const node_t *n)
{
    array_t *a = cell_array(node_cell(n));

    if (!a)
        die("%s is not an array", node_name(n));

    return a;
}

/* The cell's value, to be set */
static value_t *cell_value(const node_t *n)
{
    cell_t *c = node_cell(n);

    if (c->kind == C_ARRAY)
        die("%s is an array", node_name(n));

    c->kind = C_VALUE;
    return &c->value;
}

static void set_var(cell_t *c, value_t value)
{
    c->kind = C_VALUE;
    set_value(&c->value, value);
}

static const char *convfmt(void)
{
    const str_t *s = v_convfmt->value.str;

    return s ? s->s : "%.6g";
}

static const char *ofmt(void)
{
    const str_t *s = v_ofmt->value.str;

    return s ? s->s : "%.6g";
}

static str_t *cell_text(const cell_t *c)
{
    return to_str(&c->value, convfmt());
}

/* ------------------------------------------------------------------ */
/* Fields                                                              */
/* ------------------------------------------------------------------ */

static value_t record;          /* $0 */
static int record_old;          /* a field was set: $0 has to be put together again */
static value_t *fields;         /* [0]: $1 */
static int field_count, field_room;
static int fields_old;          /* $0 has not been split yet */
static int paragraphs;          /* RS = "": a newline separates fields too, if FS is one character */

#define MAX_FIELD 10000000

/* Where split_text() found the pieces */
typedef struct
{
    size_t start, len;
} piece_t;

static piece_t *pieces;
static size_t piece_count, piece_room;

static void add_piece(size_t start, size_t end)
{
    if (piece_count == piece_room)
        pieces = xrealloc(pieces, (piece_room = 2 * piece_room + 64) * sizeof(piece_t));

    pieces[piece_count++] = (piece_t){ start, end - start };
}

/* Splits at the matches of r, which are not empty. */
static void split_regex(const char *s, size_t len, const awk_regex_t *r)
{
    size_t start = 0, from = 0;
    regmatch_t m;

    if (len == 0)
        return;

    while (from <= len)
    {
        if (!find_regex(r, s, from, len, 1, &m))
            break;

        if (m.rm_eo == m.rm_so)
        {
            from = (size_t)m.rm_eo + 1;
            continue;
        }

        add_piece(start, (size_t)m.rm_so);
        start = from = (size_t)m.rm_eo;
    }

    add_piece(start, len);
}

/* Finds the pieces of s with separator, which means what it does in FS. */
static void split_text(const char *s, size_t len, str_t *separator, int newlines)
{
    size_t i = 0;

    piece_count = 0;

    if (separator->len == 1 && separator->s[0] == ' ')
    {
        for (;;)
        {
            while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n'))
                i++;

            if (i == len)
                return;

            size_t start = i;

            while (i < len && s[i] != ' ' && s[i] != '\t' && s[i] != '\n')
                i++;

            add_piece(start, i);
        }
    }

    if (separator->len == 0)
    {
        for (; i < len; i++)
            add_piece(i, i + 1);
    }
    else if (separator->len == 1 && separator->s[0] != '\\')
    {
        size_t start = 0;

        if (len == 0)
            return;

        for (; i < len; i++)
        {
            if (s[i] == separator->s[0] || (newlines && s[i] == '\n'))
            {
                add_piece(start, i);
                start = i + 1;
            }
        }

        add_piece(start, len);
    }
    else
        split_regex(s, len, dynamic_regex(separator));
}

static void set_field_count(int count)
{
    if (count < 0 || count > MAX_FIELD)
        die("NF is out of range");

    if (count > field_room)
    {
        int room = count + count / 2 + 16;

        fields = xrealloc(fields, (size_t)room * sizeof(value_t));
        memset(fields + field_room, 0, (size_t)(room - field_room) * sizeof(value_t));
        field_room = room;
    }

    while (field_count > count)
        drop_value(&fields[--field_count]);

    while (field_count < count)
        fields[field_count++] = string(empty_string());
}

static void split_record(void)
{
    if (!fields_old)
        return;

    fields_old = 0;

    str_t *fs = cell_text(v_fs);
    const str_t *s = record.str;

    split_text(s->s, s->len, fs, paragraphs);
    str_drop(fs);

    if (piece_count > MAX_FIELD)
        die("too many fields");

    set_field_count((int)piece_count);

    for (int i = 0; i < field_count; i++)
        set_value(&fields[i], input_value(s->s + pieces[i].start, pieces[i].len));
}

/* $0 = value, which it takes over */
static void set_record(value_t value)
{
    if (!value.str)
    {
        str_t *s = to_str(&value, convfmt());

        value = string(s);
    }

    /* Assigned text looks like input: "$0 = 10" is a number. */
    value.kind = V_INPUT;
    set_value(&record, value);
    record_old = 0;
    fields_old = 1;
}

static void join_record(void)
{
    buffer_t out = { 0 };
    str_t *ofs = cell_text(v_ofs);

    for (int i = 0; i < field_count; i++)
    {
        str_t *s = to_str(&fields[i], convfmt());

        if (i > 0)
            buffer_add(&out, ofs->s, ofs->len);

        buffer_add(&out, s->s, s->len);
        str_drop(s);
    }

    str_drop(ofs);
    set_value(&record, string(buffer_take(&out)));
    record.kind = V_INPUT;
    record_old = 0;
}

static int field_number(double n)
{
    if (!(n >= 0 && n <= MAX_FIELD))
        die("there is no field $%.0f", n);

    return (int)n;
}

/* The field, not to be changed */
static value_t *get_field(int i)
{
    static value_t none;

    /* A field that is not there is an empty text, not 0. */
    if (!none.str)
        none = string(empty_string());

    if (i == 0)
    {
        if (record_old)
            join_record();

        return &record;
    }

    split_record();
    return i <= field_count ? &fields[i - 1] : &none;
}

static void set_field(int i, value_t value)
{
    if (i == 0)
    {
        set_record(value);
        return;
    }

    split_record();

    if (i > field_count)
        set_field_count(i);

    set_value(&fields[i - 1], value);
    record_old = 1;
}

/* ------------------------------------------------------------------ */
/* Files and commands                                                  */
/* ------------------------------------------------------------------ */

/* What records are read from */
typedef struct
{
    int fd;
    char *buf;
    size_t pos, len, room;
    int ended;
} input_t;

typedef struct stream
{
    struct stream *next;
    int kind;                   /* '>', T_APPEND, '|' to a command, '<', T_GETLINE from one */
    FILE *out;
    input_t *in;
    int pid;                    /* of the command */
    char name[];
} stream_t;

static stream_t *streams;
static int exit_status;

/* The program's standard input is read by "-" too: there is only one buffer. */
static input_t *standard_input(void)
{
    static input_t in;

    return &in;
}

static input_t *new_input(int fd)
{
    input_t *in = xrealloc(NULL, sizeof(*in));

    memset(in, 0, sizeof(*in));
    in->fd = fd;
    return in;
}

static void free_input(input_t *in)
{
    if (!in || in == standard_input())
        return;

    close(in->fd);
    free(in->buf);
    free(in);
}

/* More bytes at the end of the buffer. Returns 0 if there are none. */
static int fill(input_t *in)
{
    if (in->ended)
        return 0;

    if (in->pos > 0 && in->pos >= in->len / 2)
    {
        in->len -= in->pos;
        memmove(in->buf, in->buf + in->pos, in->len);
        in->pos = 0;
    }

    if (in->room - in->len < 4096)
        in->buf = xrealloc(in->buf, in->room = 2 * in->room + 8192);

    int n;

    while ((n = (int)read(in->fd, in->buf + in->len, in->room - in->len)) < 0 && errno == EINTR)
        ;

    if (n <= 0)
    {
        in->ended = 1;
        return n;
    }

    in->len += (size_t)n;
    return 1;
}

/*
 * The next record, as RS says: *start and *len are in in->buf until the
 * next call. Returns 1, 0 at the end, -1 if reading failed.
 */
static int read_record(input_t *in, size_t *start, size_t *len)
{
    str_t *rs = cell_text(v_rs);
    size_t seen = 0;            /* bytes from pos on without a separator */
    int r = 1;

    paragraphs = rs->len == 0;

    if (paragraphs)
    {
        /* Newlines before the record do not count. */
        for (;;)
        {
            while (in->pos < in->len && in->buf[in->pos] == '\n')
                in->pos++;

            if (in->pos < in->len || (r = fill(in)) <= 0)
                break;
        }
    }

    for (;;)
    {
        size_t left = in->len - in->pos;
        const char *s = in->buf + in->pos;

        if (rs->len <= 1)
        {
            char c = paragraphs ? '\n' : rs->s[0];
            const char *p = seen < left ? memchr(s + seen, c, left - seen) : NULL;

            while (p && paragraphs && p + 1 < s + left && p[1] != '\n')
                p = memchr(p + 1, c, left - (size_t)(p + 1 - s));

            if (p && !(paragraphs && p + 1 == s + left))
            {
                *start = in->pos;
                *len = (size_t)(p - s);
                in->pos += *len + 1 + (size_t)paragraphs;
                break;
            }

            /* The first newline of two may be the last byte there is. */
            seen = p ? (size_t)(p - s) : left;
        }
        else
        {
            regmatch_t m;
            size_t from = 0;
            int found;

            /* An empty match separates nothing. */
            while ((found = left > 0 && from <= left && find_regex(dynamic_regex(rs), s, from, left, 1, &m)) &&
                   m.rm_eo == m.rm_so)
                from = (size_t)m.rm_eo + 1;

            /* It could be longer with the bytes that are still to come. */
            if (found && ((size_t)m.rm_eo < left || in->ended))
            {
                *start = in->pos;
                *len = (size_t)m.rm_so;
                in->pos += (size_t)m.rm_eo;
                break;
            }
        }

        r = fill(in);

        if (r > 0)
            continue;

        /* What is left when the input ends is a record too. */
        left = in->len - in->pos;

        if (left > 0 && rs->len > 1)
        {
            /* Once more with ended set: the separator may be right at the end. */
            regmatch_t m;

            if (find_regex(dynamic_regex(rs), in->buf + in->pos, 0, left, 1, &m) && m.rm_eo > m.rm_so)
                continue;
        }

        if (left > 0)
        {
            *start = in->pos;
            *len = left;

            if (paragraphs && in->buf[in->len - 1] == '\n')
                --*len;

            in->pos = in->len;
            r = 1;
        }
        break;
    }

    str_drop(rs);
    return r;
}

static void flush_all(void)
{
    fflush(stdout);
    fflush(stderr);

    for (stream_t *s = streams; s; s = s->next)
    {
        if (s->out)
            fflush(s->out);
    }
}

static int wait_child(int pid)
{
    int status;

    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
            return -1;
    }

    return WIFSIGNALED(status) ? 256 + WTERMSIG(status) : WEXITSTATUS(status);
}

/* Starts sh -c command with fd as its descriptor target (-1: none). */
static int start_command(const char *command, int fd, int target)
{
    flush_all();

    int pid = fork();

    if (pid == 0)
    {
        if (fd >= 0)
        {
            dup2(fd, target);
            close(fd);
        }

        execv("/bin/sh", (char *[]){ "sh", "-c", (char *)command, NULL });
        fprintf(stderr, "awk: /bin/sh: %s\n", strerror(errno));
        _exit(127);
    }

    if (pid < 0)
        die("cannot start a command: %s", strerror(errno));

    return pid;
}

/* The open stream name, opened if it is not yet. NULL if that fails */
static stream_t *open_stream(const char *name, int kind)
{
    stream_t **last = &streams;

    for (; *last; last = &(*last)->next)
    {
        stream_t *s = *last;

        /* A file being written goes on, whether with > or with >>. */
        if (strcmp(s->name, name) == 0 && (s->kind == kind || (s->kind == '>' && kind == T_APPEND) ||
                                           (s->kind == T_APPEND && kind == '>')))
            return s;
    }

    stream_t *s = xrealloc(NULL, sizeof(*s) + strlen(name) + 1);
    int fds[2], fd;

    memset(s, 0, sizeof(*s));
    s->kind = kind;
    strcpy(s->name, name);

    if (kind == '|' || kind == T_GETLINE)
    {
        int mine = kind == '|';     /* the end of the pipe that stays here */

        if (pipe(fds) != 0)
            die("cannot make a pipe: %s", strerror(errno));

        fcntl(fds[mine], F_SETFD, FD_CLOEXEC);
        s->pid = start_command(name, fds[!mine], !mine);
        close(fds[!mine]);

        if (mine)
            s->out = fdopen(fds[1], "w");
        else
            s->in = new_input(fds[0]);
    }
    else if (kind == '<')
    {
        if (strcmp(name, "-") == 0 || strcmp(name, "/dev/stdin") == 0)
            s->in = standard_input();
        else if ((fd = open(name, O_RDONLY | O_CLOEXEC)) >= 0)
            s->in = new_input(fd);
    }
    else if (strcmp(name, "/dev/stdout") == 0 || strcmp(name, "-") == 0)
        s->out = stdout;
    else if (strcmp(name, "/dev/stderr") == 0)
        s->out = stderr;
    else
    {
        fd = open(name, O_WRONLY | O_CREAT | O_CLOEXEC | (kind == '>' ? O_TRUNC : O_APPEND), 0666);

        if (fd >= 0)
            s->out = fdopen(fd, "w");
    }

    if (!s->in && !s->out)
    {
        free(s);
        return NULL;
    }

    *last = s;
    return s;
}

/* What close() returns: a command's exit code, else 0 or -1 */
static int free_stream(stream_t *s)
{
    int status = 0;

    if (s->out == stdout || s->out == stderr)
        status = fflush(s->out) == 0 ? 0 : -1;
    else if (s->out)
        status = fclose(s->out) == 0 ? 0 : -1;

    free_input(s->in);

    if (s->pid)
        status = wait_child(s->pid);

    free(s);
    return status;
}

static int close_stream(const char *name)
{
    int status = -1;

    for (stream_t **p = &streams; *p; )
    {
        stream_t *s = *p;

        if (strcmp(s->name, name) != 0)
        {
            p = &s->next;
            continue;
        }

        *p = s->next;
        status = free_stream(s);
    }

    return status;
}

static void leave(int status) __attribute__((noreturn));

static void leave(int status)
{
    if (fflush(stdout) != 0 || ferror(stdout))
    {
        fprintf(stderr, "awk: write error: %s\n", strerror(errno));
        status = 2;
    }

    while (streams)
    {
        stream_t *s = streams;

        streams = s->next;
        free_stream(s);
    }

    exit(status);
}

/* ------------------------------------------------------------------ */
/* The main input                                                      */
/* ------------------------------------------------------------------ */

static input_t *main_input;
static int next_arg = 1;
static int used_file;           /* an argument was a file: standard input is not read */

static int after_name(const char *s)
{
    int n = 0;

    if (!isalpha((unsigned char)*s) && *s != '_')
        return 0;

    while (isalnum((unsigned char)s[n]) || s[n] == '_')
        n++;

    return s[n] == '=' ? n : 0;
}

static void assign_global(global_t *g, value_t value);

/* name=value from the command line; 0 if it is not of that form */
static int assign_arg(const char *arg)
{
    int len = after_name(arg);

    if (!len)
        return 0;

    char *name = xstrdup(arg);

    name[len] = '\0';

    value_t value = string(unescape(arg + len + 1, arg + strlen(arg)));

    value.kind = V_INPUT;
    assign_global(find_global(name), value);
    free(name);
    return 1;
}

/* The next file of ARGV. Returns 0 if there is none. */
static int open_next_file(void)
{
    for (;;)
    {
        char key[16];

        if (next_arg >= (int)to_num(&v_argc->value))
        {
            if (used_file)
                return 0;

            used_file = 1;
            main_input = standard_input();
            set_var(v_fnr, number(0));
            return 1;
        }

        snprintf(key, sizeof(key), "%d", next_arg++);

        str_t *k = str_new(key, strlen(key));
        entry_t *e = array_find(cell_array(v_argv), k);
        str_t *name = e ? to_str(&e->value, convfmt()) : empty_string();
        int found = 0;

        str_drop(k);

        if (name->len && !assign_arg(name->s))
        {
            int fd = 0;

            used_file = 1;

            if (strcmp(name->s, "-") == 0)
                main_input = standard_input();
            else if ((fd = open(name->s, O_RDONLY | O_CLOEXEC)) >= 0)
                main_input = new_input(fd);

            if (fd < 0)
            {
                fflush(stdout);
                fprintf(stderr, "awk: %s: %s\n", name->s, strerror(errno));
                exit_status = 2;
            }
            else
            {
                found = 1;
                set_var(v_filename, string(str_ref(name)));
                set_var(v_fnr, number(0));
            }
        }

        str_drop(name);

        if (found)
            return 1;
    }
}

static void close_main_input(void)
{
    free_input(main_input);
    main_input = NULL;
}

static void count_up(cell_t *c)
{
    set_var(c, number(to_num(&c->value) + 1));
}

/* The next record of the files. Returns 0 at the end of the last one. */
static int next_main_record(value_t *out)
{
    size_t start, len;

    for (;;)
    {
        if (!main_input && !open_next_file())
            return 0;

        int r = read_record(main_input, &start, &len);

        if (r > 0)
            break;

        if (r < 0)
        {
            str_t *name = cell_text(v_filename);

            fflush(stdout);
            fprintf(stderr, "awk: %s: %s\n", name->s, strerror(errno));
            exit_status = 2;
            str_drop(name);
        }

        close_main_input();
    }

    *out = input_value(main_input->buf + start, len);
    count_up(v_nr);
    count_up(v_fnr);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static value_t eval(const node_t *n);
static value_t call(const node_t *n);
static value_t call_builtin(const node_t *n);

static double eval_num(const node_t *n)
{
    value_t v = eval(n);
    double num = to_num(&v);

    if (v.str)
        str_drop(v.str);

    return num;
}

static str_t *eval_str(const node_t *n)
{
    value_t v = eval(n);

    if (v.str)
        return v.str;

    return v.kind == V_NONE ? empty_string() : number_text(v.num, convfmt());
}

static int eval_true(const node_t *n)
{
    value_t v = eval(n);
    int r = is_true(&v);

    if (v.str)
        str_drop(v.str);

    return r;
}

/* a[b, ...]: the key */
static str_t *eval_key(const node_t *n)
{
    str_t *key = eval_str(n);

    if (!n->next)
        return key;

    buffer_t out = { 0 };
    str_t *subsep = cell_text(v_subsep);

    buffer_add(&out, key->s, key->len);
    str_drop(key);

    while ((n = n->next) != NULL)
    {
        key = eval_str(n);
        buffer_add(&out, subsep->s, subsep->len);
        buffer_add(&out, key->s, key->len);
        str_drop(key);
    }

    str_drop(subsep);
    return buffer_take(&out);
}

/* Something that can be assigned to */
typedef struct
{
    value_t *slot;              /* a variable or an element, else NULL */
    global_t *special;          /* NF, FS */
    int field;
} place_t;

static place_t eval_place(const node_t *n)
{
    place_t p = { NULL, NULL, -1 };

    if (n->kind == N_FIELD)
        p.field = field_number(eval_num(n->a));
    else if (n->kind == N_INDEX)
    {
        str_t *key = eval_key(n->b);

        p.slot = array_get(node_array(n->a), key);
        str_drop(key);
    }
    else if (n->kind == N_GLOBAL && n->global->special)
        p.special = n->global;
    else
        p.slot = cell_value(n);

    return p;
}

static void assign_global(global_t *g, value_t value)
{
    if (g->cell.kind == C_ARRAY)
        die("%s is an array", g->name);

    /* The fields of this record are split with the old FS. */
    if (g->special == S_FS)
        split_record();

    if (g->special == S_NF)
    {
        double count = to_num(&value);

        split_record();

        if (!(count >= 0 && count <= MAX_FIELD))
            die("NF is out of range");

        set_field_count((int)count);
        record_old = 1;
        drop_value(&value);
        return;
    }

    set_var(&g->cell, value);
}

/* Takes over value. */
static void assign_place(const place_t *p, value_t value)
{
    if (p->slot)
        set_value(p->slot, value);
    else if (p->special)
        assign_global(p->special, value);
    else
        set_field(p->field, value);
}

static double place_num(const place_t *p)
{
    if (p->slot)
        return to_num(p->slot);

    if (p->field >= 0)
        return to_num(get_field(p->field));

    if (p->special->special == S_FS)
        return to_num(&v_fs->value);

    split_record();
    return field_count;
}

static double arith(int op, double a, double b)
{
    switch (op)
    {
        case '+': return a + b;
        case '-': return a - b;
        case '*': return a * b;
        case '^': return pow(a, b);
        case '/':
            if (b == 0)
                die("division by zero");

            return a / b;
        default:
            if (b == 0)
                die("division by zero in %%");

            return isinf(b) ? a : fmod(a, b);
    }
}

static int compare_text(const str_t *a, const str_t *b)
{
    int c = memcmp(a->s, b->s, a->len < b->len ? a->len : b->len);

    return c ? c : (a->len > b->len) - (a->len < b->len);
}

static int compare(int op, value_t *a, value_t *b)
{
    int c;

    check_input(a);
    check_input(b);

    if (a->kind != V_STR && b->kind != V_STR)
    {
        double x = to_num(a), y = to_num(b);

        switch (op)
        {
            case '<':  return x < y;
            case T_LE: return x <= y;
            case T_EQ: return x == y;
            case T_NE: return x != y;
            case '>':  return x > y;
            default:   return x >= y;
        }
    }

    str_t *s = to_str(a, convfmt()), *t = to_str(b, convfmt());

    c = compare_text(s, t);
    str_drop(s);
    str_drop(t);

    switch (op)
    {
        case '<':  return c < 0;
        case T_LE: return c <= 0;
        case T_EQ: return c == 0;
        case T_NE: return c != 0;
        case '>':  return c > 0;
        default:   return c >= 0;
    }
}

/* What n means where a regular expression is wanted */
static awk_regex_t *eval_regex(const node_t *n)
{
    while (n->kind == N_GROUP && !n->a->next)
        n = n->a;

    if (n->kind == N_REGEX)
        return n->regex;

    str_t *s = eval_str(n);
    awk_regex_t *r = dynamic_regex(s);

    str_drop(s);
    return r;
}

static value_t concat(const node_t *n)
{
    const node_t *parts[64];
    str_t *texts[64];
    int count = 0;
    size_t len = 0;

    /* ((a b) c) d: all at once, from the left */
    while (n->kind == N_CONCAT && count < 63)
    {
        parts[count++] = n->b;
        n = n->a;
    }

    parts[count++] = n;

    for (int i = 0; i < count; i++)
    {
        texts[i] = eval_str(parts[count - 1 - i]);
        len += texts[i]->len;
    }

    str_t *all = str_room(len, 0);
    char *p = all->s;

    for (int i = 0; i < count; i++)
    {
        memcpy(p, texts[i]->s, texts[i]->len);
        p += texts[i]->len;
        str_drop(texts[i]);
    }

    return string(all);
}

/* x = x y: adds to x in place when no one else has the text. Else returns 0. */
static int append(const node_t *n)
{
    const node_t *to = n->a, *left = n->b;

    if (left->kind != N_CONCAT || (to->kind != N_GLOBAL && to->kind != N_LOCAL) ||
        left->a->kind != to->kind || left->a->global != to->global || left->a->index != to->index ||
        (to->kind == N_GLOBAL && to->global->special))
        return 0;

    str_t *more = eval_str(left->b);
    value_t *v = cell_value(to);
    str_t *s = to_str(v, convfmt());
    buffer_t out = { s };

    /* One reference is v's, one is ours. */
    if (v->str && s->refs == 2 && s != more)
    {
        s->refs--;
        v->str = NULL;
        buffer_add(&out, more->s, more->len);
    }
    else
    {
        out.s = NULL;
        buffer_add(&out, s->s, s->len);
        buffer_add(&out, more->s, more->len);
        str_drop(s);
    }

    str_drop(more);
    set_value(v, string(out.s));
    return 1;
}

static value_t eval_getline(const node_t *n)
{
    size_t start = 0, len = 0;
    value_t line = { V_NONE, 0, NULL };
    int r;

    if (n->op == 0)
        r = next_main_record(&line);
    else
    {
        str_t *name = eval_str(n->b);
        stream_t *s = open_stream(name->s, n->op == '<' ? '<' : T_GETLINE);

        str_drop(name);
        r = s ? read_record(s->in, &start, &len) : -1;

        if (r > 0)
            line = input_value(s->in->buf + start, len);
    }

    if (r > 0 && n->a)
    {
        place_t p = eval_place(n->a);

        assign_place(&p, line);
    }
    else if (r > 0)
        set_record(line);

    return number(r);
}

static value_t eval(const node_t *n)
{
    value_t v, w;
    place_t p;
    double x, y;

    switch (n->kind)
    {
        case N_CONST:
            return copy_value(&n->value);

        case N_REGEX:
            v = copy_value(get_field(0));
            x = has_match(n->regex, v.str);
            str_drop(v.str);
            return number(x);

        case N_GLOBAL:
            if (n->global->special == S_NF)
            {
                split_record();
                return number(field_count);
            }

        /* fall through */
        case N_LOCAL:
        {
            const cell_t *c = node_cell(n);

            if (c->kind == C_ARRAY)
                die("%s is an array", node_name(n));

            return copy_value(&c->value);
        }

        case N_FIELD:
            return copy_value(get_field(field_number(eval_num(n->a))));

        case N_INDEX:
        {
            str_t *key = eval_key(n->b);

            v = copy_value(array_get(node_array(n->a), key));
            str_drop(key);
            return v;
        }

        case N_GROUP:
            if (n->a->next)
                die("a list in parentheses is only for print and in");

            return eval(n->a);

        case N_ASSIGN:
            if (append(n))
                return copy_value(cell_value(n->a));

            v = eval(n->b);
            p = eval_place(n->a);
            assign_place(&p, copy_value(&v));
            return v;

        case N_ASSIGN_OP:
            y = eval_num(n->b);
            p = eval_place(n->a);
            x = arith(n->op, place_num(&p), y);
            assign_place(&p, number(x));
            return number(x);

        case N_BEFORE:
        case N_AFTER:
            p = eval_place(n->a);
            x = place_num(&p);
            y = n->op == '+' ? x + 1 : x - 1;
            assign_place(&p, number(y));
            return number(n->kind == N_BEFORE ? y : x);

        case N_COND:
            return eval(eval_true(n->a) ? n->b : n->c);

        case N_OR:
            return number(eval_true(n->a) || eval_true(n->b));

        case N_AND:
            return number(eval_true(n->a) && eval_true(n->b));

        case N_NOT:
            return number(!eval_true(n->a));

        case N_IN:
        {
            str_t *key = eval_key(n->a);

            x = array_find(node_array(n->b), key) != NULL;
            str_drop(key);
            return number(x);
        }

        case N_MATCH:
        {
            str_t *s = eval_str(n->a);

            x = has_match(eval_regex(n->b), s);
            str_drop(s);
            return number(n->op ? !x : x);
        }

        case N_COMPARE:
            v = eval(n->a);
            w = eval(n->b);
            x = compare(n->op, &v, &w);
            drop_value(&v);
            drop_value(&w);
            return number(x);

        case N_CONCAT:
            return concat(n);

        case N_ARITH:
            x = eval_num(n->a);
            y = eval_num(n->b);
            return number(arith(n->op, x, y));

        case N_NEGATE:
            return number(-eval_num(n->a));

        case N_PLUS:
            return number(eval_num(n->a));

        case N_CALL:
            return call(n);

        case N_BUILTIN:
            return call_builtin(n);

        default:        /* N_GETLINE */
            return eval_getline(n);
    }
}

/* ------------------------------------------------------------------ */
/* printf                                                              */
/* ------------------------------------------------------------------ */

static void format_number(buffer_t *out, const char *spec, int width, int precision, char c, double num)
{
    char few[128], *text = few;
    char format[32];
    int whole = strchr("dioxXu", c) != NULL, len;

    /* Too large for the processor's integers, or not a number */
    if (whole && !(num > -9.2e18 && num < (c == 'd' || c == 'i' ? 9.2e18 : 1.8e19)))
    {
        whole = 0;
        num = trunc(num);
        precision = 0;
        c = 'f';
    }

    if (whole)
        snprintf(format, sizeof(format), "%%%s*%sll%c", spec, precision >= 0 ? ".*" : "", c);
    else
        snprintf(format, sizeof(format), "%%%s*%s%c", spec, precision >= 0 ? ".*" : "", c);

    for (size_t room = sizeof(few);;)
    {
        if (whole)
        {
            long long i = num < 9.2e18 ? (long long)num : (long long)(unsigned long long)num;

            len = precision >= 0 ? snprintf(text, room, format, width, precision, i) :
                  snprintf(text, room, format, width, i);
        }
        else
            len = precision >= 0 ? snprintf(text, room, format, width, precision, num) :
                  snprintf(text, room, format, width, num);

        if (len < (int)room)
            break;

        room = (size_t)len + 1;
        text = xrealloc(text == few ? NULL : text, room);
    }

    buffer_add(out, text, (size_t)len);

    if (text != few)
        free(text);
}

static void pad(buffer_t *out, int count)
{
    for (; count > 0; count--)
        buffer_add(out, " ", 1);
}

/* The next argument; there may be too few */
static value_t next_value(const node_t **args)
{
    const node_t *n = *args;

    if (!n)
        return (value_t){ V_NONE, 0, NULL };

    *args = n->next;
    return eval(n);
}

static int next_int(const node_t **args)
{
    value_t v = next_value(args);
    double n = to_num(&v);

    drop_value(&v);
    return n > 1000000 ? 1000000 : n < -1000000 ? -1000000 : (int)n;
}

/* args: the format, then its arguments */
static str_t *format(const node_t *args)
{
    buffer_t out = { 0 };
    str_t *form = eval_str(args);
    const char *s = form->s, *end = s + form->len;

    args = args->next;

    while (s < end)
    {
        const char *percent = memchr(s, '%', (size_t)(end - s));

        if (!percent)
            percent = end;

        buffer_add(&out, s, (size_t)(percent - s));
        s = percent;

        if (s == end)
            break;

        char flags[8] = "";
        size_t flag_count = 0;
        int width = 0, precision = -1;

        for (s++; *s && strchr("-+ #0", *s); s++)
        {
            if (!strchr(flags, *s) && flag_count < sizeof(flags) - 1)
                flags[flag_count++] = *s;
        }

        if (*s == '*')
        {
            width = next_int(&args);
            s++;
        }
        else
        {
            while (isdigit((unsigned char)*s) && width < 1000000)
                width = width * 10 + *s++ - '0';
        }

        if (*s == '.')
        {
            precision = 0;

            if (*++s == '*')
            {
                precision = next_int(&args);
                s++;
            }
            else
            {
                while (isdigit((unsigned char)*s) && precision < 1000000)
                    precision = precision * 10 + *s++ - '0';
            }
        }

        while (*s && strchr("hlLqjzt", *s))
            s++;

        char c = *s;

        if (c == '%')
        {
            buffer_add(&out, "%", 1);
            s++;
            continue;
        }

        if (!c || !strchr("dioxXucseEfFgG", c))
        {
            /* Not a conversion: as it is */
            size_t len = (size_t)(s - percent) + (c != '\0');

            buffer_add(&out, percent, len);
            s = percent + len;
            continue;
        }

        s++;

        value_t v = next_value(&args);

        if (c == 'c' || c == 's')
        {
            char one;
            str_t *text;

            check_input(&v);

            if (c == 'c' && (v.kind == V_NUM || v.kind == V_BOTH))
            {
                one = (char)(int)fmod(trunc(v.num), 256);
                text = str_new(&one, 1);
            }
            else
                text = to_str(&v, convfmt());

            size_t len = text->len;
            int left = width < 0 || strchr(flags, '-') != NULL;

            if (c == 'c')
                len = 1;            /* of nothing: the '\0' at its end */
            else if (precision >= 0 && (size_t)precision < len)
                len = (size_t)precision;

            int space = (width < 0 ? -width : width) - (int)len;

            pad(&out, left ? 0 : space);
            buffer_add(&out, text->s, len);
            pad(&out, left ? space : 0);
            str_drop(text);
        }
        else
            format_number(&out, flags, width, precision, c, to_num(&v));

        drop_value(&v);
    }

    str_drop(form);
    return buffer_take(&out);
}

/* ------------------------------------------------------------------ */
/* Built-in functions                                                  */
/* ------------------------------------------------------------------ */

static unsigned long long random_state;
static double random_seed;

static void seed_random(double seed)
{
    random_seed = seed;
    random_state = (unsigned long long)(long long)fmod(trunc(seed), 9e15) * 0x9E3779B97F4A7C15ull + 0x1234567ull;
}

/* 0 <= n < 1 (splitmix64) */
static double next_random(void)
{
    unsigned long long z = random_state += 0x9E3779B97F4A7C15ull;

    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return (double)(long long)(z >> 11) / 9007199254740992.0;
}

/* To the nearest whole number, halves to the even one */
static double round_even(double x)
{
    double r = floor(x + 0.5);

    return r - x == 0.5 && fmod(r, 2) != 0 ? r - 1 : r;
}

static str_t *substr(const str_t *s, double start, double count)
{
    start = round_even(start);

    double end = isinf(count) ? count : start + round_even(count);

    if (start < 1)
        start = 1;

    if (!(end < (double)s->len + 1))
        end = (double)s->len + 1;

    return end > start ? str_new(s->s + (size_t)start - 1, (size_t)(end - start)) : empty_string();
}

/* The replacement of sub and gsub: & is the match, \& an & */
static void add_replacement(buffer_t *out, const str_t *with, const char *s, const regmatch_t *m)
{
    for (size_t i = 0; i < with->len; i++)
    {
        size_t slashes = 0;

        while (i + slashes < with->len && with->s[i + slashes] == '\\')
            slashes++;

        if (slashes)
        {
            int before_and = i + slashes < with->len && with->s[i + slashes] == '&';

            buffer_add(out, with->s + i, before_and ? slashes / 2 : slashes);
            i += slashes - 1;

            if (before_and && slashes % 2)
            {
                buffer_add(out, "&", 1);
                i++;
            }
        }
        else if (with->s[i] == '&')
            buffer_add(out, s + m->rm_so, (size_t)(m->rm_eo - m->rm_so));
        else
        {
            size_t n = i + 1;

            while (n < with->len && with->s[n] != '&' && with->s[n] != '\\')
                n++;

            buffer_add(out, with->s + i, n - i);
            i = n - 1;
        }
    }
}

/* gensub's: \0 or & is the match, \1... its groups */
static void add_groups(buffer_t *out, const str_t *with, const char *s, const regmatch_t *m)
{
    for (size_t i = 0; i < with->len; i++)
    {
        char c = with->s[i];
        int group = c == '&' ? 0 : -1;

        if (c == '\\' && i + 1 < with->len)
        {
            c = with->s[++i];

            if (c >= '0' && c <= '9')
                group = c - '0';
        }

        if (group < 0)
            buffer_add(out, &c, 1);
        else if (m[group].rm_so >= 0)
            buffer_add(out, s + m[group].rm_so, (size_t)(m[group].rm_eo - m[group].rm_so));
    }
}

/*
 * Replaces the matches of r in s: which = 0 all of them, else that one.
 * Returns the new text and in *count how many there were, NULL if none.
 */
static str_t *substitute(const awk_regex_t *r, const str_t *with, const str_t *s, double which, int groups, int *count)
{
    buffer_t out = { 0 };
    regmatch_t m[10];
    size_t pos = 0, copied = 0;
    long last_end = -1;
    double number = 0;

    *count = 0;

    while (pos <= s->len && find_regex(r, s->s, pos, s->len, groups ? 10 : 1, m))
    {
        /* Nothing, right after the last match, is not a match of its own. */
        if (m[0].rm_eo == m[0].rm_so && m[0].rm_so == last_end)
        {
            pos = (size_t)last_end + 1;
            last_end = -1;
            continue;
        }

        number++;
        last_end = m[0].rm_eo;

        if (which == 0 || number == which)
        {
            buffer_add(&out, s->s + copied, (size_t)m[0].rm_so - copied);

            if (groups)
                add_groups(&out, with, s->s, m);
            else
                add_replacement(&out, with, s->s, m);

            copied = (size_t)m[0].rm_eo;
            ++*count;

            if (which)
                break;
        }

        pos = (size_t)m[0].rm_eo + (m[0].rm_eo == m[0].rm_so);
    }

    if (!*count)
        return NULL;

    buffer_add(&out, s->s + copied, s->len - copied);
    return buffer_take(&out);
}

static value_t do_sub(const node_t *re, int all)
{
    const node_t *with_node = re->next, *target = with_node->next;
    awk_regex_t *r;
    int count, own = re->kind != N_REGEX;
    awk_regex_t copy;

    /* The replacement and the target may use other regular expressions: keep this one. */
    if (own)
    {
        str_t *source = eval_str(re);

        memset(&copy, 0, sizeof(copy));
        compile_regex(&copy, source);
        str_drop(source);
        r = &copy;
    }
    else
        r = re->regex;

    str_t *with = eval_str(with_node), *text;
    place_t p;

    while (target->kind == N_GROUP && !target->a->next)
        target = target->a;

    int can_set = is_lvalue(target);

    if (can_set)
    {
        p = eval_place(target);

        if (p.slot)
            text = to_str(p.slot, convfmt());
        else if (p.field >= 0)
            text = to_str(get_field(p.field), convfmt());
        else
            text = eval_str(target);
    }
    else
        text = eval_str(target);

    str_t *new = substitute(r, with, text, all ? 0 : 1, 0, &count);

    if (new)
    {
        if (can_set)
            assign_place(&p, string(new));
        else
            str_drop(new);
    }

    str_drop(with);
    str_drop(text);

    if (own)
        free_regex(&copy);

    return number(count);
}

static value_t do_gensub(const node_t *re)
{
    awk_regex_t copy = { 0 };
    str_t *source = re->kind == N_REGEX ? str_ref(re->regex->source) : eval_str(re);
    str_t *with = eval_str(re->next), *how = eval_str(re->next->next);
    const node_t *target = re->next->next->next;
    str_t *text;
    int count;

    if (target)
        text = eval_str(target);
    else
        text = to_str(get_field(0), convfmt());

    const char *end;
    double which = how->s[0] == 'g' || how->s[0] == 'G' ? 0 : trunc(scan_number(how->s, &end));

    if (which < 1 && how->s[0] != 'g' && how->s[0] != 'G')
        which = 1;

    compile_regex(&copy, source);

    str_t *new = substitute(&copy, with, text, which, 1, &count);

    free_regex(&copy);
    str_drop(source);
    str_drop(with);
    str_drop(how);

    if (!new)
        return string(text);

    str_drop(text);
    return string(new);
}

static value_t do_match(const node_t *args)
{
    str_t *s = eval_str(args);
    awk_regex_t *r = eval_regex(args->next);
    const node_t *into = args->next->next;
    regmatch_t m[10];
    int found = find_regex(r, s->s, 0, s->len, into ? 10 : 1, m);

    if (into)
    {
        array_t *a = node_array(into);

        array_clear(a);

        for (size_t i = 0; found && i < 10; i++)
        {
            if (m[i].rm_so >= 0)
                array_set_number(a, i, input_value(s->s + m[i].rm_so, (size_t)(m[i].rm_eo - m[i].rm_so)));
        }
    }

    str_drop(s);
    set_var(v_rstart, number(found ? (double)m[0].rm_so + 1 : 0));
    set_var(v_rlength, number(found ? (double)(m[0].rm_eo - m[0].rm_so) : -1));
    return copy_value(&v_rstart->value);
}

static value_t do_split(const node_t *args)
{
    str_t *s = eval_str(args);
    const node_t *by = args->next->next;

    piece_count = 0;

    if (by && by->kind == N_REGEX)
        split_regex(s->s, s->len, by->regex);
    else
    {
        str_t *separator = by ? eval_str(by) : cell_text(v_fs);

        split_text(s->s, s->len, separator, 0);
        str_drop(separator);
    }

    array_t *a = node_array(args->next);

    array_clear(a);

    for (size_t i = 0; i < piece_count; i++)
        array_set_number(a, i + 1, input_value(s->s + pieces[i].start, pieces[i].len));

    str_drop(s);
    return number((double)piece_count);
}

static value_t do_length(const node_t *arg)
{
    str_t *s;

    if (arg && (arg->kind == N_GLOBAL || arg->kind == N_LOCAL))
    {
        cell_t *c = node_cell(arg);

        while (c->kind == C_REF)
            c = c->ref;

        if (c->kind == C_ARRAY)
            return number((double)c->array->count);
    }

    s = arg ? eval_str(arg) : to_str(get_field(0), convfmt());

    double len = (double)s->len;

    str_drop(s);
    return number(len);
}

/* strftime(format, seconds) */
static value_t do_strftime(const node_t *args)
{
    str_t *form = args ? eval_str(args) : str_new("%a %b %d %H:%M:%S %Y", 20);
    time_t t = args && args->next ? (time_t)eval_num(args->next) : time(NULL);
    char text[256];
    size_t len = strftime(text, sizeof(text), form->s, localtime(&t));

    str_drop(form);
    return string(str_new(text, len));
}

/* mktime("YYYY MM DD HH MM SS") */
static value_t do_mktime(const node_t *args)
{
    str_t *s = eval_str(args);
    struct tm tm;

    memset(&tm, 0, sizeof(tm));

    int n = sscanf(s->s, "%d %d %d %d %d %d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec);

    str_drop(s);
    tm.tm_year -= 1900;
    tm.tm_mon--;
    return number(n == 6 ? (double)mktime(&tm) : -1);
}

static value_t do_fflush(const node_t *args)
{
    str_t *name = args ? eval_str(args) : NULL;
    int r = 0;

    if (!name || !name->len)
        flush_all();
    else
    {
        r = -1;

        for (stream_t *s = streams; s; s = s->next)
        {
            if (s->out && strcmp(s->name, name->s) == 0)
                r = fflush(s->out);
        }
    }

    if (name)
        str_drop(name);

    return number(r);
}

static unsigned long long bits(double n)
{
    if (!(n >= 0 && n < 1.8e19))
        die("bit operations take numbers from 0 to 2^64 - 1");

    return (unsigned long long)n;
}

static value_t do_bits(int which, const node_t *args)
{
    unsigned long long a = bits(eval_num(args)), b = args->next ? bits(eval_num(args->next)) : 0;

    switch (which)
    {
        case B_AND:    a &= b; break;
        case B_OR:     a |= b; break;
        case B_XOR:    a ^= b; break;
        case B_LSHIFT: a = b < 64 ? a << b : 0; break;
        case B_RSHIFT: a = b < 64 ? a >> b : 0; break;
        default:       a = ~a & 0x1FFFFFFFFFFFFFull; break;    /* as many bits as a double can hold */
    }

    return number((double)a);
}

static value_t do_strtonum(const node_t *args)
{
    value_t v = eval(args);
    double n = to_num(&v);

    if (v.str)
    {
        const char *s = v.str->s;

        while (isspace((unsigned char)*s))
            s++;

        if (*s == '0' && s[strspn(s, "01234567")] != '.' && s[1])
            n = (double)strtoull(s, NULL, 0);
    }

    drop_value(&v);
    return number(n);
}

static value_t call_builtin(const node_t *n)
{
    const node_t *args = n->a;
    str_t *s, *t;
    double x, y;

    switch (n->op)
    {
        case B_LENGTH: return do_length(args);
        case B_SPLIT:  return do_split(args);
        case B_SUB:    return do_sub(args, 0);
        case B_GSUB:   return do_sub(args, 1);
        case B_GENSUB: return do_gensub(args);
        case B_MATCH:  return do_match(args);
        case B_SPRINTF: return string(format(args));

        case B_SUBSTR:
            s = eval_str(args);
            x = eval_num(args->next);
            y = args->next->next ? eval_num(args->next->next) : HUGE_VAL;
            t = isnan(x) || isnan(y) ? empty_string() : substr(s, x, y);
            str_drop(s);
            return string(t);

        case B_INDEX:
        {
            s = eval_str(args);
            t = eval_str(args->next);

            const char *p = find_text(s->s, s->len, t->s, t->len);

            x = p ? (double)(p - s->s) + 1 : 0;
            str_drop(s);
            str_drop(t);
            return number(x);
        }

        case B_TOLOWER:
        case B_TOUPPER:
            s = eval_str(args);
            t = str_new(s->s, s->len);
            str_drop(s);

            for (size_t i = 0; i < t->len; i++)
                t->s[i] = (char)(n->op == B_TOLOWER ? tolower((unsigned char)t->s[i]) : toupper((unsigned char)t->s[i]));

            return string(t);

        case B_SIN:  return number(sin(eval_num(args)));
        case B_COS:  return number(cos(eval_num(args)));
        case B_EXP:  return number(exp(eval_num(args)));
        case B_LOG:  return number(log(eval_num(args)));
        case B_SQRT: return number(sqrt(eval_num(args)));
        case B_INT:  return number(trunc(eval_num(args)));
        case B_RAND: return number(next_random());

        case B_ATAN2:
            y = eval_num(args);
            x = eval_num(args->next);
            return number(atan2(y, x));

        case B_SRAND:
            x = random_seed;
            seed_random(args ? eval_num(args) : (double)time(NULL));
            return number(x);

        case B_SYSTEM:
            s = eval_str(args);
            x = wait_child(start_command(s->s, -1, 0));
            str_drop(s);
            return number(x);

        case B_CLOSE:
            s = eval_str(args);
            x = close_stream(s->s);
            str_drop(s);
            return number(x);

        case B_FFLUSH:   return do_fflush(args);
        case B_SYSTIME:  return number((double)time(NULL));
        case B_STRFTIME: return do_strftime(args);
        case B_MKTIME:   return do_mktime(args);
        case B_STRTONUM: return do_strtonum(args);
        default:         return do_bits(n->op, args);
    }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

typedef enum { X_GO_ON, X_BREAK, X_CONTINUE, X_RETURN, X_NEXT, X_NEXTFILE, X_EXIT } exec_t;

static value_t returned;        /* by the function that is returning */
static jmp_buf *out_of_functions;       /* next and exit in a function */

static exec_t run(const node_t *n);

static void leave_frame(void)
{
    frame_t *f = frame;

    frame = f->up;

    for (int i = 0; i < f->count; i++)
    {
        cell_t *c = &f->cells[i];

        drop_value(&c->value);

        if (c->kind == C_ARRAY && c->owned)
        {
            array_clear(c->array);
            free(c->array);
        }
    }

    free(f->cells);
}

static value_t call(const node_t *n)
{
    const function_t *f = n->function;
    frame_t new = { NULL, f->param_count, NULL };
    int i = 0;

    check_stack();
    new.cells = xrealloc(NULL, ((size_t)f->param_count + 1) * sizeof(cell_t));
    memset(new.cells, 0, ((size_t)f->param_count + 1) * sizeof(cell_t));

    for (const node_t *arg = n->a; arg; arg = arg->next, i++)
    {
        cell_t *to = &new.cells[i];

        if ((arg->kind == N_GLOBAL && !arg->global->special) || arg->kind == N_LOCAL)
        {
            cell_t *c = node_cell(arg);

            while (c->kind == C_REF)
                c = c->ref;

            if (c->kind == C_ARRAY)
            {
                to->kind = C_ARRAY;
                to->array = c->array;
                continue;
            }

            if (c->kind == C_UNSET)
            {
                to->kind = C_REF;
                to->ref = c;
                continue;
            }
        }

        to->value = eval(arg);
        to->kind = C_VALUE;
    }

    new.up = frame;
    frame = &new;

    exec_t r = run(f->body);

    if (r >= X_NEXT)
        longjmp(*out_of_functions, r);

    leave_frame();

    value_t v = returned;

    returned = (value_t){ V_NONE, 0, NULL };
    return v;
}

static void print(const node_t *n)
{
    FILE *out = stdout;
    str_t *text = NULL;

    /* All is worked out first: the arguments may print something too. */
    if (n->kind == N_PRINTF)
        text = format(n->a);
    else if (!n->a)
        text = to_str(get_field(0), ofmt());
    else if (!n->a->next)
    {
        value_t v = eval(n->a);

        text = to_str(&v, ofmt());
        drop_value(&v);
    }
    else
    {
        buffer_t line = { 0 };
        str_t *ofs = cell_text(v_ofs);

        for (const node_t *a = n->a; a; a = a->next)
        {
            value_t v = eval(a);
            str_t *s = to_str(&v, ofmt());

            buffer_add(&line, s->s, s->len);

            if (a->next)
                buffer_add(&line, ofs->s, ofs->len);

            str_drop(s);
            drop_value(&v);
        }

        str_drop(ofs);
        text = buffer_take(&line);
    }

    if (n->op)
    {
        str_t *name = eval_str(n->b);

        if (!name->len)
            die("print to a file without a name");

        stream_t *s = open_stream(name->s, n->op);

        if (!s)
            die("%s: %s", name->s, strerror(errno));

        str_drop(name);
        out = s->out;
    }

    fwrite(text->s, 1, text->len, out);
    str_drop(text);

    if (n->kind == N_PRINT)
    {
        const str_t *ors = v_ors->value.str;

        if (ors)
            fwrite(ors->s, 1, ors->len, out);
        else
        {
            text = cell_text(v_ors);
            fwrite(text->s, 1, text->len, out);
            str_drop(text);
        }
    }

    if (ferror(out) && out != stderr)
        die("write error: %s", strerror(errno));
}

static exec_t for_in(const node_t *n)
{
    array_t *a = node_array(n->c);
    size_t count = 0;
    str_t **keys = xrealloc(NULL, (a->count + 1) * sizeof(str_t *));
    exec_t r = X_GO_ON;

    /* The loop may change the array. */
    for (const entry_t *e = a->first; e; e = e->next)
        keys[count++] = str_ref(e->key);

    for (size_t i = 0; i < count; i++)
    {
        if (r == X_GO_ON)
        {
            place_t p = eval_place(n->a);

            assign_place(&p, string(str_ref(keys[i])));
            r = run(n->b);

            if (r == X_CONTINUE)
                r = X_GO_ON;
        }

        str_drop(keys[i]);
    }

    free(keys);
    return r == X_BREAK ? X_GO_ON : r;
}

static exec_t loop(const node_t *n)
{
    if (n->d)
        run(n->d);

    for (int first = 1;; first = 0)
    {
        if (n->a && !(first && n->kind == N_DO) && !eval_true(n->a))
            return X_GO_ON;

        if (n->b)
        {
            exec_t r = run(n->b);

            if (r == X_BREAK)
                return X_GO_ON;

            if (r != X_GO_ON && r != X_CONTINUE)
                return r;
        }

        if (n->c)
            run(n->c);
    }
}

/* n and the statements after it */
static exec_t run(const node_t *n)
{
    for (; n; n = n->next)
    {
        exec_t r = X_GO_ON;
        value_t v;

        source_line = n->line;

        switch (n->kind)
        {
            case N_EXPR:
                v = eval(n->a);

                if (v.str)
                    str_drop(v.str);
                break;

            case N_PRINT:
            case N_PRINTF:
                print(n);
                break;

            case N_IF:
                if (eval_true(n->a))
                    r = run(n->b);
                else if (n->c)
                    r = run(n->c);
                break;

            case N_WHILE:
            case N_DO:
            case N_FOR:
                r = loop(n);
                break;

            case N_FOR_IN:
                r = for_in(n);
                break;

            case N_BLOCK:
                r = run(n->a);
                break;

            case N_NEXT:
                return X_NEXT;

            case N_NEXTFILE:
                return X_NEXTFILE;

            case N_BREAK:
                return X_BREAK;

            case N_CONTINUE:
                return X_CONTINUE;

            case N_EXIT:
                if (n->a)
                    exit_status = (int)eval_num(n->a) & 0xFF;

                return X_EXIT;

            case N_RETURN:
                if (n->a)
                {
                    v = eval(n->a);
                    set_value(&returned, v);
                }

                return X_RETURN;

            default:    /* N_DELETE */
                if (!n->b)
                    array_clear(node_array(n->a));
                else
                {
                    str_t *key = eval_key(n->b);

                    array_delete(node_array(n->a), key);
                    str_drop(key);
                }
                break;
        }

        if (r != X_GO_ON)
            return r;
    }

    return X_GO_ON;
}

/* Whether the rule is for the record there is now */
static int applies(rule_t *r)
{
    if (!r->from)
        return 1;

    if (!r->to)
        return eval_true(r->from);

    if (!r->inside && !eval_true(r->from))
        return 0;

    r->inside = !eval_true(r->to);
    return 1;
}

static exec_t run_rules(rule_t *rules)
{
    static const node_t print_record = { .kind = N_PRINT };
    jmp_buf here;
    jmp_buf *volatile old = out_of_functions;
    frame_t *volatile old_frame = frame;
    volatile exec_t r = X_GO_ON;
    int jumped;

    out_of_functions = &here;

    if ((jumped = setjmp(here)) == 0)
    {
        for (rule_t *rule = rules; rule && r == X_GO_ON; rule = rule->next)
        {
            if (rule->from)
                source_line = rule->from->line;

            if (!applies(rule))
                continue;

            if (rule->no_body)
                print(&print_record);
            else
                r = run(rule->body->a);
        }
    }
    else
    {
        r = (exec_t)jumped;

        while (frame != old_frame)
            leave_frame();
    }

    out_of_functions = old;
    return r;
}

static void run_main(void)
{
    value_t line;

    if (begin_rules && run_rules(begin_rules) == X_EXIT)
        goto end;

    if (main_rules || end_rules)
    {
        while (next_main_record(&line))
        {
            set_record(line);

            exec_t r = run_rules(main_rules);

            if (r == X_EXIT)
                goto end;

            if (r == X_NEXTFILE)
                close_main_input();
        }
    }

end:
    run_rules(end_rules);
    leave(exit_status);
}

/* ------------------------------------------------------------------ */
/* Start                                                               */
/* ------------------------------------------------------------------ */

static cell_t *make_var(const char *name, const char *value)
{
    cell_t *c = &find_global(name)->cell;

    if (value)
        set_var(c, string(str_new(value, strlen(value))));

    return c;
}

static void make_variables(void)
{
    v_fs = make_var("FS", " ");
    v_rs = make_var("RS", "\n");
    v_ofs = make_var("OFS", " ");
    v_ors = make_var("ORS", "\n");
    v_subsep = make_var("SUBSEP", "\034");
    v_convfmt = make_var("CONVFMT", "%.6g");
    v_ofmt = make_var("OFMT", "%.6g");
    v_filename = make_var("FILENAME", "");
    v_nr = make_var("NR", NULL);
    v_fnr = make_var("FNR", NULL);
    v_rstart = make_var("RSTART", NULL);
    v_rlength = make_var("RLENGTH", NULL);
    v_argc = make_var("ARGC", NULL);
    v_argv = make_var("ARGV", NULL);

    set_var(v_nr, number(0));
    set_var(v_fnr, number(0));
    set_var(v_rstart, number(0));
    set_var(v_rlength, number(-1));
    find_global("NF")->special = S_NF;
    find_global("NF")->cell.kind = C_VALUE;
    find_global("FS")->special = S_FS;

    array_t *env = cell_array(make_var("ENVIRON", NULL));

    for (char **e = environ; e && *e; e++)
    {
        char *entry = xstrdup(*e), *eq = strchr(entry, '=');

        if (eq)
        {
            *eq = '\0';
            array_set(env, entry, input_value(eq + 1, strlen(eq + 1)));
        }

        free(entry);
    }

    set_record(string(empty_string()));
}

/* Adds the file to the program text. */
static void read_program(buffer_t *program, const char *path)
{
    int fd = strcmp(path, "-") == 0 ? STDIN_FILENO : open(path, O_RDONLY), n;
    char buf[4096];

    if (fd < 0)
        fatal(2, path);

    while ((n = (int)read(fd, buf, sizeof(buf))) > 0)
        buffer_add(program, buf, (size_t)n);

    if (n < 0)
        fatal(2, path);

    buffer_add(program, "\n", 1);
    close(fd);
}

static void usage(void)
{
    fprintf(stderr, "usage: awk [-F fs] [-v name=value]... 'program' [file | name=value]...\n"
                    "       awk [-F fs] [-v name=value]... -f progfile... [file | name=value]...\n");
    exit(2);
}

int main(int argc, char **argv)
{
    buffer_t program = { 0 };
    char base;
    int c;

    stack_base = &base;
    start("awk");
    make_variables();
    seed_random(0);

    while ((c = getopt(argc, argv, "F:v:f:")) != -1)
    {
        switch (c)
        {
            case 'F':
                /* -Ft is a tab, as POSIX has it. */
                if (strcmp(optarg, "t") == 0)
                    optarg = "\t";

                set_var(v_fs, string(unescape(optarg, optarg + strlen(optarg))));
                break;

            case 'v':
                if (!assign_arg(optarg))
                    die("-v %s: not name=value", optarg);
                break;

            case 'f':
                read_program(&program, optarg);
                break;

            default:
                usage();
        }
    }

    if (!program.s)
    {
        if (optind >= argc)
            usage();

        buffer_add(&program, argv[optind], strlen(argv[optind]));
        optind++;
    }

    parse_program(program.s->s);

    array_t *args = cell_array(v_argv);

    array_set_number(args, 0, string(str_new("awk", 3)));

    for (int i = optind; i < argc; i++)
        array_set_number(args, (size_t)(i - optind) + 1, input_value(argv[i], strlen(argv[i])));

    set_var(v_argc, number(argc - optind + 1));
    run_main();
    return 0;
}
