#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

/*
 * more [file...]: page through files or stdin, one screen at a time.
 *
 *   tcc big.c 2>&1 | more
 *
 * The whole input is read first, so you can also scroll back:
 *   Space, f, PgDn    next screen          b, PgUp     previous screen
 *   Enter, j, Down    next line            k, Up       previous line
 *   g, Home           first line           G, End      last line
 *   /text             find text            n           find next
 *   q, Esc, Ctrl+C    quit
 *
 * Keys come from the keyboard (getkey), not stdin, so stdin can be a
 * pipe. Text that fits on one screen is printed as it is, and so is
 * everything when stdout is not the console (more file > copy).
 */

#define SCREEN_COLS 80
#define SCREEN_ROWS 25
#define PAGE_ROWS   (SCREEN_ROWS - 1)   /* then a status line */
#define TAB_WIDTH   8

/* One screen row: a piece of an input line at most SCREEN_COLS wide. */
typedef struct
{
    char *text;
    int len;
    int line;       /* input line number, from 1 */
} row_t;

static row_t *rows;
static int row_count, row_cap;
static int line_count;

static char pattern[64];
static char message[SCREEN_COLS];

/* Screen output, sent in one write per refresh. */
static char out[8192];
static int out_len;

static void flush_out(void)
{
    if (out_len > 0)
        write(STDOUT_FILENO, out, (size_t)out_len);

    out_len = 0;
}

static void emit(const char *s, int n)
{
    if (out_len + n > (int)sizeof(out))
        flush_out();

    if (n > (int)sizeof(out))
    {
        write(STDOUT_FILENO, s, (size_t)n);
        return;
    }

    memcpy(out + out_len, s, (size_t)n);
    out_len += n;
}

static void emits(const char *s)
{
    emit(s, (int)strlen(s));
}

static void die(const char *why)
{
    fprintf(stderr, "more: %s\n", why);
    exit(1);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

static void add_row(const char *text, int len, int line)
{
    if (row_count == row_cap)
    {
        row_cap = row_cap ? row_cap * 2 : 256;
        rows = realloc(rows, (size_t)row_cap * sizeof(row_t));

        if (!rows)
            die("out of memory");
    }

    char *copy = malloc((size_t)len + 1);

    if (!copy)
        die("out of memory");

    memcpy(copy, text, (size_t)len);
    copy[len] = '\0';

    rows[row_count].text = copy;
    rows[row_count].len = len;
    rows[row_count].line = line;
    row_count++;
}

/* Splits one input line (without '\n') into screen rows: tabs expanded,
   other control characters shown as '?'. */
static void add_line(const char *s, int n)
{
    char buf[SCREEN_COLS];
    int col = 0;

    line_count++;

    for (int i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)s[i];
        int spaces = 1;

        if (c == '\t')
            spaces = TAB_WIDTH - col % TAB_WIDTH;
        else if (c == '\r' && i == n - 1)
            continue;               /* CRLF text */
        else if (c < ' ' || c >= 0x7F)
            c = '?';

        while (spaces-- > 0)
        {
            if (col == SCREEN_COLS)
            {
                add_row(buf, col, line_count);
                col = 0;

                if (c == '\t')
                    break;          /* a tab never continues on the next row */
            }

            buf[col++] = c == '\t' ? ' ' : (char)c;
        }
    }

    add_row(buf, col, line_count);
}

/* Reads all of fd into rows. Returns 0, or -1 on a read error. */
static int load(int fd)
{
    size_t cap = 4096, len = 0;
    char *data = malloc(cap);

    if (!data)
        die("out of memory");

    for (;;)
    {
        if (len == cap)
        {
            cap *= 2;
            data = realloc(data, cap);

            if (!data)
                die("out of memory");
        }

        int n = read(fd, data + len, cap - len);

        if (n < 0)
        {
            free(data);
            return -1;
        }

        if (n == 0)
            break;

        len += (size_t)n;
    }

    size_t start = 0;

    for (size_t i = 0; i < len; i++)
    {
        if (data[i] == '\n')
        {
            add_line(data + start, (int)(i - start));
            start = i + 1;
        }
    }

    if (start < len)
        add_line(data + start, (int)(len - start));

    free(data);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Screen                                                              */
/* ------------------------------------------------------------------ */

static int top;     /* first row on the screen */

static int max_top(void)
{
    return row_count > PAGE_ROWS ? row_count - PAGE_ROWS : 0;
}

static void clamp_top(void)
{
    if (top > max_top())
        top = max_top();

    if (top < 0)
        top = 0;
}

/* One row, with matches of the search pattern in reverse video. */
static void draw_row(const row_t *r)
{
    int plen = (int)strlen(pattern);
    int i = 0;

    while (i < r->len)
    {
        const char *hit = plen ? strstr(r->text + i, pattern) : NULL;

        if (!hit)
        {
            emit(r->text + i, r->len - i);
            break;
        }

        int at = (int)(hit - r->text);

        emit(r->text + i, at - i);
        emits("\033[7m");
        emit(hit, plen);
        emits("\033[0m");
        i = at + plen;
    }
}

static void refresh(void)
{
    char pos[24];

    emits("\033[?25l");

    for (int y = 0; y < PAGE_ROWS; y++)
    {
        snprintf(pos, sizeof(pos), "\033[%d;1H\033[K", y + 1);
        emits(pos);

        if (top + y < row_count)
            draw_row(&rows[top + y]);
        else
            emits("\033[34m~\033[0m");
    }

    /* Status line: kept under 80 columns so the screen never scrolls. */
    char status[SCREEN_COLS];
    int last = top + PAGE_ROWS < row_count ? top + PAGE_ROWS : row_count;

    if (message[0])
        snprintf(status, sizeof(status), "%s", message);
    else
        snprintf(status, sizeof(status), "lines %d-%d of %d  %s  (q quit, / find)",
                 row_count ? rows[top].line : 0,
                 last ? rows[last - 1].line : 0,
                 line_count,
                 top >= max_top() ? "(END)" : "--More--");

    snprintf(pos, sizeof(pos), "\033[%d;1H\033[K\033[7m", SCREEN_ROWS);
    emits(pos);
    emits(status);
    emits("\033[0m");
    flush_out();

    message[0] = '\0';
}

/* Reads a line on the status line. Returns 0, or -1 if cancelled. */
static int prompt(const char *label, char *buf, int size)
{
    int len = 0;
    char pos[24];

    buf[0] = '\0';

    for (;;)
    {
        snprintf(pos, sizeof(pos), "\033[%d;1H\033[K", SCREEN_ROWS);
        emits(pos);
        emits(label);
        emits(buf);
        emits("\033[?25h");
        flush_out();

        int c = getkey();

        if (c == '\n')
            return 0;

        if (c < 0 || c == 27 || c == KEY_CTRL('C'))
            return -1;

        if (c == '\b')
        {
            if (len > 0)
                buf[--len] = '\0';
        }
        else if (c >= ' ' && c < 0x7F && len < size - 1 &&
                 (int)strlen(label) + len < SCREEN_COLS - 2)
        {
            buf[len++] = (char)c;
            buf[len] = '\0';
        }
    }
}

/* Puts the next row after `from` that contains the pattern at the top. */
static void find_next(int from)
{
    if (!pattern[0])
    {
        snprintf(message, sizeof(message), "No search pattern");
        return;
    }

    for (int i = from; i < row_count; i++)
    {
        if (strstr(rows[i].text, pattern))
        {
            top = i;
            clamp_top();
            return;
        }
    }

    snprintf(message, sizeof(message), "Pattern not found: %.50s", pattern);
}

static void page(void)
{
    /* Keys as keys: Ctrl+C quits instead of killing the whole pipeline. */
    tcsetpgrp(0);

    for (;;)
    {
        refresh();

        int c = getkey();

        switch (c)
        {
        case 'q': case 'Q': case 27: case KEY_CTRL('C'): case -1:
            goto done;

        case ' ': case 'f': case KEY_PGDN: case KEY_CTRL('F'):
            if (top >= max_top())
                goto done;          /* like more: Space at the end leaves */
            top += PAGE_ROWS;
            break;

        case 'b': case KEY_PGUP: case KEY_CTRL('B'):
            top -= PAGE_ROWS;
            break;

        case '\n': case 'j': case KEY_DOWN:
            top++;
            break;

        case 'k': case KEY_UP:
            top--;
            break;

        case 'd': case KEY_CTRL('D'):
            top += PAGE_ROWS / 2;
            break;

        case 'u': case KEY_CTRL('U'):
            top -= PAGE_ROWS / 2;
            break;

        case 'g': case '<': case KEY_HOME:
            top = 0;
            break;

        case 'G': case '>': case KEY_END:
            top = max_top();
            break;

        case '/':
        {
            char buf[sizeof(pattern)];

            if (prompt("/", buf, sizeof(buf)) == 0 && buf[0])
            {
                strcpy(pattern, buf);
                find_next(top + 1);
            }
            break;
        }

        case 'n':
            find_next(top + 1);
            break;
        }

        clamp_top();
    }

done:
    /* Leave the text on the screen and the cursor on the last line. */
    {
        char pos[32];

        snprintf(pos, sizeof(pos), "\033[%d;1H\033[K\033[?25h", SCREEN_ROWS);
        emits(pos);
        flush_out();
    }

    tcsetpgrp(getpgid(0));
}

/* ------------------------------------------------------------------ */

/* Not a terminal: copy everything through unchanged. */
static int copy(int fd)
{
    char buf[4096];
    int n;

    while ((n = read(fd, buf, sizeof(buf))) > 0)
    {
        if (write(STDOUT_FILENO, buf, (size_t)n) != n)
            return -1;
    }

    return n;
}

int main(int argc, char **argv)
{
    int interactive = isatty(STDOUT_FILENO);
    int status = 0;
    int files = argc - 1;

    for (int i = 1; i <= files || (files == 0 && i == 1); i++)
    {
        const char *path = files ? argv[i] : NULL;
        int fd = path ? open(path, O_RDONLY) : STDIN_FILENO;

        if (fd < 0)
        {
            fprintf(stderr, "more: %s: %s\n", path, strerror(errno));
            status = 1;
            continue;
        }

        if (!interactive)
        {
            if (copy(fd) < 0)
            {
                fprintf(stderr, "more: %s: %s\n", path ? path : "stdin", strerror(errno));
                status = 1;
            }
        }
        else
        {
            if (files > 1)
            {
                char header[SCREEN_COLS];

                snprintf(header, sizeof(header), ":::::::::::::: %.50s ::::::::::::::", path);
                add_line(header, (int)strlen(header));
            }

            if (load(fd) < 0)
            {
                fprintf(stderr, "more: %s: %s\n", path ? path : "stdin", strerror(errno));
                status = 1;
            }
        }

        if (path)
            close(fd);
    }

    if (!interactive || row_count == 0)
        return status;

    /* Fits on one screen: just print it. */
    if (row_count <= PAGE_ROWS)
    {
        for (int i = 0; i < row_count; i++)
        {
            emit(rows[i].text, rows[i].len);

            if (rows[i].len < SCREEN_COLS)
                emits("\n");
        }

        flush_out();
        return status;
    }

    emits("\033[2J");
    page();

    return status;
}
