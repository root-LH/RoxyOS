#include <ctype.h>
#include <limits.h>
#include <sys/stat.h>
#include "lines.h"
#include "options.h"

/*
 * patch [options] [file] < changes: makes the changes diff has written
 * (unified, context or normal; git's too). Exit status 1 if some could not
 * be made, 2 after an error.
 *   -i file  the changes, instead of standard input; -d dir  goes there first
 *   -p n     leaves out the first n directories of the file names in the patch;
 *            without it only the last part of the name counts
 *   -R  undoes the changes; -N  leaves out what seems to be done already
 *   -F n  so many lines around a change may differ (2); -l  so may the blank space
 *   -b  keeps the old file as file.orig (done anyway if a change did not fit exactly)
 *   -o file  the result, -r file  what could not be done (- : nowhere)
 *   -E  removes files that become empty; -s  says only what went wrong
 *   -f  does not check for a reversed patch, -t  reverses such a patch
 *   --dry-run  changes nothing
 *
 * A change whose lines are not where they should be is looked for nearby.
 * What does not fit anywhere goes to file.rej. Never asks anything.
 */

typedef struct
{
    char type;                  /* ' ', '-', '+' */
    char *p;
    size_t len;                 /* with the '\n', if there is one */
} hunk_line_t;

typedef struct
{
    long from[2], count[2];     /* first line (as in the patch) and number of lines, before and after */
    hunk_line_t *line;
    int lines;
} hunk_t;

typedef struct
{
    char *name[2], *index;      /* before, after; NULL = not given */
    int absent[2];              /* the file does not exist then */
    char *heading[2];           /* the "---" and "+++" lines, for the rejects */
    char *moved[2];             /* git: renamed or copied from, to */
    int copied;
    hunk_t *hunk;
    int hunks;
    int first_line;             /* of the patch, for messages */
} patch_t;

static text_t input;            /* the patch file */
static int at;                  /* its next line */

static int reverse, forward, force, batch, dry_run, silent, backup, remove_empty, loose;
static int no_mismatch_backup;
static long strip = -1, max_fuzz = 2;
static const char *out_name, *reject_name;
static int status;

static void malformed(int line)
{
    fflush(stdout);
    fprintf(stderr, "patch: **** malformed patch at line %d: ", line + 1);

    if (line < input.count)
        fwrite(input.line[line].p, 1, input.line[line].len, stderr);
    else
        fprintf(stderr, "it ends too early\n");

    exit(2);
}

/* ------------------------------------------------------------------ */
/* Reading patches                                                     */
/* ------------------------------------------------------------------ */

static int starts(int line, const char *s)
{
    size_t len = strlen(s);

    return line < input.count && input.line[line].len >= len && memcmp(input.line[line].p, s, len) == 0;
}

/* Line without its end (malloc'ed) */
static char *line_text(int line)
{
    line_t l = input.line[line];
    char *s = xrealloc(NULL, l.len + 1);

    while (l.len > 0 && (l.p[l.len - 1] == '\n' || l.p[l.len - 1] == '\r'))
        l.len--;

    memcpy(s, l.p, l.len);
    s[l.len] = '\0';
    return s;
}

/* Whether a date means "there is no such file": the beginning of 1970, in any time zone */
static int is_epoch(const char *date)
{
    int year, month, day, hour, minute, second, used = 0, zone = 0;

    if (strstr(date, "Jan  1 00:00:00 1970"))
        return 1;

    if (sscanf(date, " %d-%d-%d %d:%d:%d%n", &year, &month, &day, &hour, &minute, &second, &used) != 6)
        return 0;

    date += used;

    if (*date == '.')
        date += 1 + strspn(date + 1, "0123456789");

    sscanf(date, " %d", &zone);

    long seconds = hour * 3600L + minute * 60 + second - (zone / 100 * 3600L + zone % 100 * 60);

    if (year == 1969 && month == 12 && day == 31)
        seconds -= 86400;
    else if (year != 1970 || month != 1 || day != 1)
        return 0;

    return seconds == 0;
}

/* git writes names with unusual characters as C strings. Returns what is after the '"'. */
static const char *unquote(const char *s, char *out)
{
    for (s++; *s && *s != '"'; s++)
    {
        if (*s != '\\' || !s[1])
        {
            *out++ = *s;
            continue;
        }

        s++;

        if (*s >= '0' && *s <= '7')
        {
            int c = 0;

            for (int i = 0; i < 3 && *s >= '0' && *s <= '7'; i++)
                c = c * 8 + *s++ - '0';

            s--;
            *out++ = (char)c;
            continue;
        }

        const char *from = "abfnrtv", *to = "\a\b\f\n\r\t\v", *k = strchr(from, *s);

        *out++ = k ? to[k - from] : *s;
    }

    *out = '\0';
    return *s ? s + 1 : s;
}

/* The file name at s (malloc'ed); NULL for /dev/null. *date: what follows it */
static char *parse_name(const char *s, const char **date)
{
    char *name = xrealloc(NULL, strlen(s) + 1);

    s += strspn(s, " \t");

    if (*s == '"')
        *date = unquote(s, name);
    else
    {
        /* A name with spaces in it is ended by a tab. */
        size_t len = strcspn(s, strchr(s, '\t') ? "\t" : " ");

        memcpy(name, s, len);
        name[len] = '\0';
        *date = s + len;
    }

    if (strcmp(name, "/dev/null") != 0)
        return name;

    free(name);
    return NULL;
}

/* A header line that names the file before (side 0) or after the change */
static void read_heading(patch_t *p, int side, int line)
{
    const char *date;
    char *text = line_text(line);

    p->heading[side] = text;
    free(p->name[side]);
    p->name[side] = parse_name(text + 4, &date);
    p->absent[side] |= !p->name[side] || is_epoch(date);
}

static hunk_t *new_hunk(patch_t *p)
{
    p->hunk = xrealloc(p->hunk, (size_t)(p->hunks + 1) * sizeof(hunk_t));
    memset(&p->hunk[p->hunks], 0, sizeof(hunk_t));

    return &p->hunk[p->hunks++];
}

static void add_line(hunk_t *h, char type, char *p, size_t len)
{
    /* Room for a power of two */
    if ((h->lines & (h->lines - 1)) == 0)
        h->line = xrealloc(h->line, (size_t)(h->lines ? 2 * h->lines : 1) * sizeof(hunk_line_t));

    h->line[h->lines++] = (hunk_line_t){ type, p, len };
}

/* Goes past "\ No newline at end of file", which is about the line before. */
static void read_no_newline(size_t *len)
{
    if (starts(at, "\\ "))
    {
        at++;
        *len -= *len > 0;
    }
}

/* "5,3" or "5" (count 1). Returns what follows, NULL if there is no number. */
static char *read_range(char *s, long *from, long *count)
{
    char *end;

    if (!isdigit((unsigned char)*s))
        return NULL;

    *from = strtol(s, &end, 10);
    *count = 1;

    if (*end == ',')
    {
        if (!isdigit((unsigned char)end[1]))
            return NULL;

        *count = strtol(end + 1, &end, 10);
    }

    /* More than a file can have; also keeps the sums below from overflowing */
    return *from > INT_MAX / 4 || *count > INT_MAX / 4 ? NULL : end;
}

static int unified_range(int line, hunk_t *h)
{
    char *text = line_text(line), *s = text + 4;
    int ok = strncmp(text, "@@ -", 4) == 0 && (s = read_range(s, &h->from[0], &h->count[0])) != NULL &&
             strncmp(s, " +", 2) == 0 && (s = read_range(s + 2, &h->from[1], &h->count[1])) != NULL &&
             strncmp(s, " @@", 3) == 0;

    free(text);
    return ok;
}

static void read_unified(patch_t *p)
{
    hunk_t range;

    while (at < input.count && unified_range(at, &range))
    {
        hunk_t *h = new_hunk(p);
        long left[2] = { range.count[0], range.count[1] };

        *h = range;
        h->line = NULL;
        h->lines = 0;
        at++;

        while (left[0] > 0 || left[1] > 0)
        {
            if (at >= input.count)
                malformed(at);

            line_t l = input.line[at];
            char type = *l.p;

            /* Mail programs like to drop the space of an empty line. */
            if (type == '\n' || (type == '\r' && l.len == 2))
                type = ' ';
            else
                l.p++, l.len--;

            if ((type != ' ' && type != '-' && type != '+') ||
                (type != '+' && left[0]-- <= 0) || (type != '-' && left[1]-- <= 0))
                malformed(at);

            at++;
            read_no_newline(&l.len);
            add_line(h, type, l.p, l.len);
        }
    }
}

/* "*** 1,5 ****" or "--- 1,5 ----"; the second number is a line, not a count. */
static int context_range(int line, char mark, long *from, long *count)
{
    if (line >= input.count)
        return 0;

    char *text = line_text(line), *s = NULL;

    if (text[0] == mark && text[1] == mark && text[2] == mark && text[3] == ' ')
    {
        char *digits = text + 4;

        s = read_range(digits, from, count);

        if (s && memchr(digits, ',', (size_t)(s - digits)))
            *count = *count - *from + 1;
        else if (s && *from == 0)
            *count = 0;
    }

    int ok = s && *count >= 0 && s[0] == ' ' && s[1] == mark && s[2] == mark;

    free(text);
    return ok;
}

/* One half of a hunk in context format. type[0..2]: what may be at the start of its lines */
static void read_half(hunk_t *half, long count, const char *types)
{
    /* Left out if the other half shows the same lines */
    if (at >= input.count || (count > 0 && (!strchr(types, *input.line[at].p) ||
        (input.line[at].len > 1 && input.line[at].p[1] != ' '))))
        return;

    for (long i = 0; i < count; i++)
    {
        if (at >= input.count)
            malformed(at);

        line_t l = input.line[at];
        char type = *l.p;

        if (l.len >= 2 && strchr(types, type) && l.p[1] == ' ')
            l.p += 2, l.len -= 2;
        else if (type == '\n' || type == '\r')
            type = ' ';
        else if (type == ' ' && l.len == 2)
            l.p++, l.len--;
        else
            malformed(at);

        at++;
        read_no_newline(&l.len);
        add_line(half, type, l.p, l.len);
    }
}

static void read_context(patch_t *p)
{
    while (starts(at, "***************"))
    {
        hunk_t *h = new_hunk(p), half[2];
        int i = 0, k = 0;

        memset(half, 0, sizeof(half));
        at++;

        if (!context_range(at, '*', &h->from[0], &h->count[0]))
            malformed(at);

        at++;

        /* Without lines the next one is the "---" of the other half. */
        if (!context_range(at, '-', &h->from[1], &h->count[1]))
            read_half(&half[0], h->count[0], " -!");

        if (!context_range(at, '-', &h->from[1], &h->count[1]))
            malformed(at);

        at++;
        read_half(&half[1], h->count[1], " +!");

        /* The two halves as one: old lines, new lines, then what they share */
        while (i < half[0].lines || k < half[1].lines)
        {
            hunk_line_t *a = i < half[0].lines ? &half[0].line[i] : NULL;
            hunk_line_t *b = k < half[1].lines ? &half[1].line[k] : NULL;

            if (a && a->type != ' ')
                add_line(h, '-', a->p, a->len), i++;
            else if (b && b->type != ' ')
                add_line(h, '+', b->p, b->len), k++;
            else
            {
                /* A half that was left out is the lines the other one has in common. */
                if ((!a && half[0].lines) || (!b && half[1].lines))
                    malformed(at - 1);

                hunk_line_t *l = a ? a : b;

                add_line(h, ' ', l->p, l->len);
                i += a != NULL;
                k += b != NULL;
            }
        }

        long count[2] = { 0, 0 };

        for (i = 0; i < h->lines; i++)
        {
            count[0] += h->line[i].type != '+';
            count[1] += h->line[i].type != '-';
        }

        if (count[0] != h->count[0] || count[1] != h->count[1])
            malformed(at - 1);

        free(half[0].line);
        free(half[1].line);
    }
}

/* "5,6c7", "5a6,7", "5,6d4". Returns the letter, 0 if line is something else. */
static char normal_range(int line, hunk_t *h)
{
    if (line >= input.count || !isdigit((unsigned char)*input.line[line].p))
        return 0;

    char *text = line_text(line), *s, kind = 0;

    if ((s = read_range(text, &h->from[0], &h->count[0])) && strchr("acd", *s) && *s)
    {
        kind = *s;

        if (memchr(text, ',', (size_t)(s - text)))
            h->count[0] -= h->from[0] - 1;

        char *second = s + 1;

        if (!(s = read_range(second, &h->from[1], &h->count[1])) || *s)
            kind = 0;
        else if (strchr(second, ','))
            h->count[1] -= h->from[1] - 1;

        if (kind == 'a')
            h->count[0] = 0;
        else if (kind == 'd')
            h->count[1] = 0;

        if (h->count[0] < 0 || h->count[1] < 0)
            kind = 0;
    }

    free(text);
    return kind;
}

static void read_normal(patch_t *p)
{
    hunk_t range;
    char kind;

    while ((kind = normal_range(at, &range)))
    {
        hunk_t *h = new_hunk(p);

        *h = range;
        h->line = NULL;
        h->lines = 0;
        at++;

        for (int side = 0; side < 2; side++)
        {
            if (side == 1 && kind == 'c')
            {
                if (!starts(at, "---"))
                    malformed(at);
                at++;
            }

            for (long i = 0; i < h->count[side]; i++)
            {
                if (!starts(at, side ? ">" : "<") || input.line[at].len < 2)
                    malformed(at);

                line_t l = input.line[at++];
                size_t skip = l.p[1] == ' ' || l.p[1] == '\t' ? 2 : 1;

                l.p += skip;
                l.len -= skip;
                read_no_newline(&l.len);
                add_line(h, side ? '+' : '-', l.p, l.len);
            }
        }
    }
}

/* Mail and other systems may have put a CR at the end of every line. */
static void drop_returns(patch_t *p)
{
    for (int i = 0; i < p->hunks; i++)
    {
        for (int k = 0; k < p->hunk[i].lines; k++)
        {
            hunk_line_t *l = &p->hunk[i].line[k];

            if (l->len >= 2 && l->p[l->len - 1] == '\n' && l->p[l->len - 2] == '\r')
                l->p[--l->len - 1] = '\n';
        }
    }
}

static char *after(int line, const char *what)
{
    const char *rest;
    char *text = line_text(line), *name = NULL;

    if (strncmp(text, what, strlen(what)) == 0)
    {
        /* These names have no quotes unless they need them, and may have spaces. */
        const char *s = text + strlen(what);

        name = *s == '"' ? parse_name(s, &rest) : xstrdup(s);
    }

    free(text);
    return name;
}

/* The next patch in the input: what is to be done to one file. Returns 0 if there is none. */
static int next_patch(patch_t *p)
{
    hunk_t range;
    int git = 0;

    memset(p, 0, sizeof(*p));

    for (; at < input.count; at++)
    {
        p->first_line = at;

        if (starts(at, "diff --git "))
        {
            /* The one before had no lines to change: a new empty file, a new name. */
            if (git && (p->moved[1] || p->absent[0] || p->absent[1]))
                return 1;

            memset(p, 0, sizeof(*p));
            git = 1;

            /* "a/name b/name": both the same unless it is renamed */
            char *text = line_text(at), *names = text + 11;
            size_t len = strlen(names);

            if (*names == '"')
            {
                const char *rest;

                p->name[0] = parse_name(names, &rest);
                p->name[1] = parse_name(rest, &rest);
            }
            else if (len % 2 && names[len / 2] == ' ')
            {
                names[len / 2] = '\0';
                p->name[0] = xstrdup(names);
                p->name[1] = xstrdup(names + len / 2 + 1);
            }

            free(text);
        }
        else if (git && starts(at, "new file mode "))
            p->absent[0] = 1;
        else if (git && starts(at, "deleted file mode "))
            p->absent[1] = 1;
        else if (git && (starts(at, "rename from ") || starts(at, "copy from ")))
        {
            p->copied = starts(at, "copy");
            p->moved[0] = after(at, p->copied ? "copy from " : "rename from ");
        }
        else if (git && (starts(at, "rename to ") || starts(at, "copy to ")))
            p->moved[1] = after(at, starts(at, "copy") ? "copy to " : "rename to ");
        else if (git && starts(at, "GIT binary patch"))
        {
            fflush(stdout);
            fprintf(stderr, "patch: **** git binary patches are not supported (line %d)\n", at + 1);
            exit(2);
        }
        else if (starts(at, "Index: "))
        {
            const char *rest;
            char *text = line_text(at);

            free(p->index);
            p->index = parse_name(text + 7, &rest);
            free(text);
        }
        else
        {
            int unified = starts(at, "--- ") && starts(at + 1, "+++ ") && at + 2 < input.count &&
                          unified_range(at + 2, &range);
            int context = !unified && starts(at, "*** ") && starts(at + 1, "--- ") &&
                          starts(at + 2, "***************");

            if (unified || context)
            {
                line_t l = input.line[at];
                int returns = l.len >= 2 && l.p[l.len - 2] == '\r';

                read_heading(p, 0, at);
                read_heading(p, 1, at + 1);
                at += 2;

                if (unified)
                    read_unified(p);
                else
                    read_context(p);

                if (returns)
                    drop_returns(p);

                /* A date can be wrong about it, the lines cannot. */
                for (int side = 0; side < 2; side++)
                    p->absent[side] &= p->hunks == 1 && p->hunk[0].count[side] == 0;

                return 1;
            }

            if (normal_range(at, &range) &&
                (starts(at + 1, "< ") || starts(at + 1, "> ") || starts(at + 1, "<\t") || starts(at + 1, ">\t")))
            {
                read_normal(p);
                return 1;
            }
        }
    }

    return git && (p->moved[1] || p->absent[0] || p->absent[1]);
}

static void swap(void *a, void *b, size_t size)
{
    char *p = a, *q = b;

    while (size--)
    {
        char c = *p;

        *p++ = *q;
        *q++ = c;
    }
}

/* Makes hunk h the change back, with what is taken away first as usual. */
static void reverse_hunk(hunk_t *h)
{
    hunk_line_t *sorted = xrealloc(NULL, (size_t)h->lines * sizeof(hunk_line_t) + 1);
    int n = 0;

    swap(&h->from[0], &h->from[1], sizeof(long));
    swap(&h->count[0], &h->count[1], sizeof(long));

    for (int i = 0; i < h->lines; )
    {
        int end = i;

        if (h->line[i].type == ' ')
        {
            sorted[n++] = h->line[i++];
            continue;
        }

        while (end < h->lines && h->line[end].type != ' ')
            end++;

        for (int k = i; k < end; k++)
        {
            if (h->line[k].type == '+')
                sorted[n] = h->line[k], sorted[n++].type = '-';
        }

        for (int k = i; k < end; k++)
        {
            if (h->line[k].type == '-')
                sorted[n] = h->line[k], sorted[n++].type = '+';
        }

        i = end;
    }

    free(h->line);
    h->line = sorted;
}

static void reverse_patch(patch_t *p)
{
    swap(&p->name[0], &p->name[1], sizeof(char *));
    swap(&p->absent[0], &p->absent[1], sizeof(int));
    swap(&p->heading[0], &p->heading[1], sizeof(char *));

    if (!p->copied)
        swap(&p->moved[0], &p->moved[1], sizeof(char *));

    for (int i = 0; i < p->hunks; i++)
        reverse_hunk(&p->hunk[i]);
}

static void free_patch(patch_t *p)
{
    for (int i = 0; i < 2; i++)
    {
        free(p->name[i]);
        free(p->heading[i]);
        free(p->moved[i]);
    }

    for (int i = 0; i < p->hunks; i++)
        free(p->hunk[i].line);

    free(p->hunk);
    free(p->index);
}

/* ------------------------------------------------------------------ */
/* Which file                                                          */
/* ------------------------------------------------------------------ */

/* name without the first directories (-p), or NULL if it is not one to touch */
static const char *usable_name(const char *name)
{
    if (!name)
        return NULL;

    const char *s = name;

    if (strip < 0)
    {
        const char *slash = strrchr(name, '/');

        s = slash ? slash + 1 : name;
    }

    for (long n = strip; n > 0; n--)
    {
        s = strchr(s, '/');

        if (!s)
            return NULL;

        s += strspn(s, "/");
    }

    if (!*s)
        return NULL;

    /* Whoever wrote the patch decides about files here, not elsewhere. */
    int outside = *s == '/';

    for (const char *p = s; *p; p += strcspn(p, "/"), p += strspn(p, "/"))
        outside |= strncmp(p, "..", 2) == 0 && (p[2] == '/' || !p[2]);

    if (outside)
    {
        printf("Ignoring potentially dangerous file name %s\n", s);
        return NULL;
    }

    return s;
}

static int parts(const char *name)
{
    int n = 1;

    while ((name = strchr(name, '/')))
    {
        name += strspn(name, "/");
        n++;
    }

    return n;
}

static size_t base_len(const char *name)
{
    const char *slash = strrchr(name, '/');

    return strlen(slash ? slash + 1 : name);
}

/* The file to change: one that exists, with the shortest name. NULL if there is none. */
static const char *choose_file(const patch_t *p)
{
    const char *name[3] = { usable_name(p->name[0]), NULL, NULL };
    const char *best = NULL;

    /* Both are usually the same: a warning about it once is enough. */
    name[1] = p->name[0] && p->name[1] && strcmp(p->name[0], p->name[1]) == 0 ? name[0] : usable_name(p->name[1]);
    name[2] = name[0] || name[1] ? NULL : usable_name(p->index);

    /* Between equals the first in the patch, reversed or not */
    if (reverse)
        swap(&name[0], &name[1], sizeof(char *));

    for (int i = 0; i < 3; i++)
    {
        if (!name[i] || access(name[i], F_OK) != 0)
            continue;

        int order = !best ? -1 : parts(name[i]) - parts(best);

        if (order == 0)
            order = (int)base_len(name[i]) - (int)base_len(best);
        if (order == 0)
            order = (int)strlen(name[i]) - (int)strlen(best);

        if (order < 0)
            best = name[i];
    }

    if (best)
        return best;

    /* A file that is not there can only be made. */
    if (p->absent[0] || (p->hunks == 1 && p->hunk[0].count[0] == 0 && p->hunk[0].from[0] == 0))
        return name[!reverse] ? name[!reverse] : name[reverse] ? name[reverse] : name[2];

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Making the changes                                                  */
/* ------------------------------------------------------------------ */

static text_t old;              /* the file before */
static int done;                /* its lines that are copied to the output already */

static struct
{
    line_t *line;
    int count, room;
} new;

static void emit(char *p, size_t len)
{
    if (new.count == new.room)
    {
        new.room = new.room ? new.room * 2 : 256;
        new.line = xrealloc(new.line, (size_t)new.room * sizeof(line_t));
    }

    new.line[new.count++] = (line_t){ p, len };
}

static int same_line(const line_t *a, const hunk_line_t *b)
{
    if (!loose)
        return a->len == b->len && memcmp(a->p, b->p, a->len) == 0;

    const char *p = a->p, *p_end = p + a->len, *q = b->p, *q_end = q + b->len;

    /* -l: any blank space is like any other, at the end of the line even none */
    for (;;)
    {
        const char *p0 = p, *q0 = q;

        while (p < p_end && isspace((unsigned char)*p))
            p++;
        while (q < q_end && isspace((unsigned char)*q))
            q++;

        if (p == p_end || q == q_end)
            return p == p_end && q == q_end;

        if ((p > p0) != (q > q0) || *p++ != *q++)
            return 0;
    }
}

/* Whether h fits at line pos of the old file, but for its first and last so many lines */
static int fits(const hunk_t *h, long pos, long skip_first, long skip_last)
{
    long i = 0, end = h->count[0] - skip_last;

    for (int k = 0; k < h->lines && i < end; k++)
    {
        if (h->line[k].type == '+')
            continue;

        if (i >= skip_first && (pos + i >= old.count || !same_line(&old.line[pos + i], &h->line[k])))
            return 0;

        i++;
    }

    return 1;
}

/* How many lines at the start (last 0) or end of h are not changed */
static long unchanged(const hunk_t *h, int last)
{
    int n = 0;

    while (n < h->lines && h->line[last ? h->lines - 1 - n : n].type == ' ')
        n++;

    return n;
}

/*
 * Finds the line (from 0) of the old file where h fits, nearest to guess;
 * -1 if there is none. fuzz: so many lines at either end may differ.
 * A hunk with fewer unchanged lines on one side was at that end of the
 * file, and can only be there.
 */
static long locate(const hunk_t *h, long guess, long fuzz, long *skip_first, long *skip_last)
{
    long before = unchanged(h, 0), behind = unchanged(h, 1);
    long most = before > behind ? before : behind;
    long first = fuzz - (most - before), last = fuzz - (most - behind);

    *skip_first = first > 0 ? first : 0;
    *skip_last = last > 0 ? last : 0;

    /* Nothing to look for: only the number says where, as far as the file goes. */
    if (h->count[0] == 0)
        return guess < done ? done : guess > old.count ? old.count : guess;

    long low = done, high = old.count - (h->count[0] - *skip_last);

    if (first < 0 && h->from[0] <= 1)
        high = high < 0 ? high : 0;

    if (last < 0)
        low = old.count - h->count[0] > low ? old.count - h->count[0] : low;

    if (low > high)
        return -1;

    long farthest = guess - low > high - guess ? guess - low : high - guess;

    for (long d = 0; d <= farthest; d++)
    {
        if (guess + d >= low && guess + d <= high && fits(h, guess + d, *skip_first, *skip_last))
            return guess + d;
        if (d > 0 && guess - d >= low && guess - d <= high && fits(h, guess - d, *skip_first, *skip_last))
            return guess - d;
    }

    return -1;
}

/*
 * Copies the old file up to pos, then h as far as its last change: the
 * unchanged lines after that may be the first ones of the next hunk too.
 */
static void apply(const hunk_t *h, long pos)
{
    int lines = h->lines - (int)unchanged(h, 1);

    while (done < pos)
    {
        emit(old.line[done].p, old.line[done].len);
        done++;
    }

    for (int k = 0; k < lines; k++)
    {
        const hunk_line_t *l = &h->line[k];

        if (l->type == '+')
        {
            emit(l->p, l->len);
            continue;
        }

        /* What the file has, which may differ from the patch */
        if (l->type == ' ')
            emit(old.line[done].p, old.line[done].len);

        done++;
    }
}

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

static void make_parents(const char *path)
{
    char *copy = xstrdup(path);

    for (char *p = copy + 1; *p && (p = strchr(p, '/')); p++)
    {
        *p = '\0';
        mkdir(copy, 0777);
        *p = '/';
    }

    free(copy);
}

/* Writes lines to path; a line without an end gets one if there are more. */
static void write_lines(const char *path, const char *mode, const line_t *line, int count)
{
    FILE *f = fopen(path, mode);

    if (!f)
        fatal(2, path);

    setvbuf(f, NULL, _IOFBF, 8192);

    for (int i = 0; i < count; i++)
    {
        fwrite(line[i].p, 1, line[i].len, f);

        if (i + 1 < count && (line[i].len == 0 || line[i].p[line[i].len - 1] != '\n'))
            fputc('\n', f);
    }

    int bad = fflush(f) != 0 || ferror(f);

    if (fclose(f) != 0 || bad)
        fatal(2, path);
}

/* Replaces path with the new lines, or makes it. The old file stays until the new one is complete. */
static void write_file(const char *path, unsigned int mode)
{
    const char *slash = strrchr(path, '/');
    size_t dir = slash ? (size_t)(slash + 1 - path) : 0;
    char *temp = xrealloc(NULL, dir + 32);

    memcpy(temp, path, dir);
    sprintf(temp + dir, ".patch%d", (int)getpid());
    make_parents(path);

    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, mode & 0777);

    if (fd < 0)
        fatal(2, path);

    close(fd);
    write_lines(temp, "w", new.line, new.count);

    if (rename(temp, path) != 0)
    {
        int error = errno;

        unlink(temp);
        errno = error;
        fatal(2, path);
    }

    free(temp);
}

/* path.orig gets the old lines, unless an earlier patch of this run has made it. */
static void write_backup(const char *path)
{
    static char **made;
    static int count;

    for (int i = 0; i < count; i++)
    {
        if (strcmp(made[i], path) == 0)
            return;
    }

    char *name = xrealloc(NULL, strlen(path) + 6);

    write_lines(strcat(strcpy(name, path), ".orig"), "w", old.line, old.count);
    free(name);
    made = xrealloc(made, (size_t)(count + 1) * sizeof(char *));
    made[count++] = xstrdup(path);
}

static void remove_file(const char *path)
{
    char *dir = xstrdup(path), *slash;

    if (unlink(path) != 0)
        fatal(2, path);

    /* The directories too, if that was all they had */
    while ((slash = strrchr(dir, '/')) && slash != dir)
    {
        *slash = '\0';

        if (rmdir(dir) != 0)
            break;
    }

    free(dir);
}

static void put_range(FILE *f, char sign, long from, long count)
{
    if (count == 1)
        fprintf(f, " %c%ld", sign, from);
    else
        fprintf(f, " %c%ld,%ld", sign, from, count);
}

/* Adds a hunk that could not be applied to path.rej. */
static void write_reject(const char *path, const patch_t *p, const hunk_t *h, int first)
{
    FILE *f = fopen(path, first ? "w" : "a");

    if (!f)
        fatal(2, path);

    setvbuf(f, NULL, _IOFBF, 4096);

    if (first)
    {
        /* The names as they were, whatever the format */
        for (int side = 0; side < 2; side++)
            fprintf(f, "%s %s\n", side ? "+++" : "---", p->heading[side] ? p->heading[side] + 4 :
                    p->name[side] ? p->name[side] : "/dev/null");
    }

    fputs("@@", f);
    put_range(f, '-', h->from[0], h->count[0]);
    put_range(f, '+', h->from[1], h->count[1]);
    fputs(" @@\n", f);

    for (int i = 0; i < h->lines; i++)
    {
        const hunk_line_t *l = &h->line[i];

        fputc(l->type, f);
        fwrite(l->p, 1, l->len, f);

        if (l->len == 0 || l->p[l->len - 1] != '\n')
            fputs("\n\\ No newline at end of file\n", f);
    }

    int bad = fflush(f) != 0 || ferror(f);

    if (fclose(f) != 0 || bad)
        fatal(2, path);
}

/* ------------------------------------------------------------------ */

/* "2 out of 3 hunks FAILED -- saving rejects to file x.rej" */
static void report(int bad, int total, const char *what, const char *rejects)
{
    printf("%d out of %d hunk%s %s", bad, total, total == 1 ? "" : "s", what);

    if (rejects)
        printf(" -- saving rejects to file %s", rejects);

    putchar('\n');
    status = status ? status : 1;
}

static void skip_patch(const patch_t *p, const char *why)
{
    printf("%s  Skipping patch.\n", why);
    report(p->hunks, p->hunks, "ignored", NULL);
}

/* Does what p says to the file called name (NULL: the one p names). */
static void do_patch(patch_t *p, const char *name)
{
    static int outputs, rejects;
    struct stat st = { .st_mode = S_IFREG | 0666 };
    const char *target = NULL;
    int exists;

    if (reverse)
        reverse_patch(p);

    if (!name && p->moved[0] && p->moved[1])
    {
        /* The names after "rename from" and "to" are without the a/ and b/ that -p takes away. */
        long saved = strip;

        strip = strip > 0 ? strip - 1 : strip;
        name = usable_name(p->moved[0]);
        target = usable_name(p->moved[1]);
        strip = saved;

        if (!name || !target || access(name, F_OK) != 0)
            name = target = NULL;
    }
    else if (!name)
        name = choose_file(p);

    if (!name)
    {
        printf("can't find file to patch at input line %d (is -p right?)", p->first_line + 1);
        skip_patch(p, "");
        return;
    }

    if (!target)
        target = name;

    exists = stat(name, &st) == 0;

    if (exists && !S_ISREG(st.st_mode))
    {
        printf("File %s is not a regular file -- refusing to patch", name);
        skip_patch(p, "");
        return;
    }

    free_text(&old);
    new.count = 0;
    done = 0;

    if (exists)
    {
        int fd = open(name, O_RDONLY);

        if (fd < 0 || read_text(&old, fd) != 0)
            fatal(2, name);

        close(fd);
    }

    if (target != name && access(target, F_OK) == 0)
    {
        printf("The next patch would %s %s to %s,\nwhich already exists!", p->copied ? "copy" : "rename", name, target);
        skip_patch(p, "");
        return;
    }

    if (p->absent[0] && old.count > 0 && !force)
    {
        printf("The next patch would create the file %s,\nwhich already exists!", name);
        skip_patch(p, "");
        return;
    }

    if (!silent)
    {
        printf("%s file %s", dry_run ? "checking" : "patching", out_name ? out_name : target);

        if (out_name)
            printf(" (read from %s)", name);
        else if (target != name)
            printf(" (%s from %s)", p->copied ? "copied" : "renamed", name);

        putchar('\n');
    }

    /* Where the rejects go: a name of its own for each file, or all to the one of -r */
    char *reject = xrealloc(NULL, strlen(out_name ? out_name : target) + 5);

    strcat(strcpy(reject, out_name ? out_name : target), ".rej");

    if (reject_name)
    {
        free(reject);
        reject = strcmp(reject_name, "-") == 0 ? NULL : xstrdup(reject_name);
    }

    if (!reject_name)
        rejects = 0;

    int failed = 0, inexact = 0, ignored = 0;
    long offset = 0, grown = 0;

    for (int i = 0; i < p->hunks; i++)
    {
        hunk_t *h = &p->hunk[i];
        long pos = -1, fuzz = 0, skip_first = 0, skip_last = 0;

        /* As a line from 0; with nothing before the change, the number is of the line it comes after. */
        long guess = h->from[0] - (h->count[0] > 0) + offset;

        for (; !ignored && fuzz <= max_fuzz; fuzz++)
        {
            long most = unchanged(h, 0) > unchanged(h, 1) ? unchanged(h, 0) : unchanged(h, 1);

            if (fuzz > most)
                break;

            pos = locate(h, guess, fuzz, &skip_first, &skip_last);

            if (pos >= 0)
                break;

            if (i == 0 && !force)
            {
                /* Does it fit the other way round? */
                long s, t;
                int fits_back;

                reverse_hunk(h);
                fits_back = h->count[0] > 0 && locate(h, h->from[0] - 1, fuzz, &s, &t) >= 0;
                reverse_hunk(h);

                if (!fits_back)
                    continue;

                if (batch && !forward)
                {
                    printf("%s  Assuming -R.\n", "Reversed (or previously applied) patch detected!");
                    reverse_patch(p);
                    guess = h->from[0] - (h->count[0] > 0);
                    pos = locate(h, guess, fuzz, &skip_first, &skip_last);
                    break;
                }

                printf("Reversed (or previously applied) patch detected!  Skipping patch.\n");
                ignored = 1;
            }
        }

        if (pos < 0)
        {
            failed++;

            if (!ignored && !silent)
                printf("Hunk #%d FAILED at %ld.\n", i + 1, h->from[0] + (h->count[0] == 0) + grown);

            if (reject && !dry_run)
                write_reject(reject, p, h, rejects++ == 0);

            continue;
        }

        offset += pos - guess;
        apply(h, pos);

        if (fuzz || offset)
        {
            inexact = 1;

            if (!silent)
            {
                printf("Hunk #%d succeeded at %ld", i + 1, pos + 1 + grown);

                if (fuzz)
                    printf(" with fuzz %ld", fuzz);
                if (offset)
                    printf(" (offset %ld line%s)", offset, offset == 1 ? "" : "s");

                printf(".\n");
            }
        }

        grown += h->count[1] - h->count[0];
    }

    if (failed)
        report(failed, p->hunks, ignored ? "ignored" : "FAILED", dry_run ? NULL : reject);

    free(reject);

    while (done < old.count)
    {
        emit(old.line[done].p, old.line[done].len);
        done++;
    }

    if (dry_run)
        return;

    if (out_name)
    {
        write_lines(out_name, outputs++ ? "a" : "w", new.line, new.count);
        return;
    }

    /* Nothing was changed. */
    if (failed == p->hunks && p->hunks > 0)
        return;

    if (exists && (backup || ((inexact || failed) && !no_mismatch_backup)))
        write_backup(name);

    if (p->absent[1] && new.count > 0)
    {
        printf("Not deleting file %s as content differs from patch\n", name);
        status = status ? status : 1;
    }

    if (new.count == 0 && (p->absent[1] || remove_empty) && !failed)
    {
        if (exists)
            remove_file(name);

        return;
    }

    write_file(target, st.st_mode);

    if (target != name && !p->copied)
        remove_file(name);
}

int main(int argc, char **argv)
{
    static const long_option_t long_options[] =
    {
        { "input", 'i', 1 }, { "directory", 'd', 1 }, { "strip", 'p', 1 }, { "reverse", 'R', 0 },
        { "forward", 'N', 0 }, { "fuzz", 'F', 1 }, { "ignore-whitespace", 'l', 0 }, { "backup", 'b', 0 },
        { "output", 'o', 1 }, { "reject-file", 'r', 1 }, { "remove-empty-files", 'E', 0 },
        { "silent", 's', 0 }, { "quiet", 's', 0 }, { "force", 'f', 0 }, { "batch", 't', 0 },
        { "unified", 'u', 0 }, { "context", 'c', 0 }, { "normal", 'n', 0 },
        { "dry-run", '\1', 0 }, { "no-backup-if-mismatch", '\2', 0 }, { NULL, 0, 0 },
    };
    const char *name[2] = { NULL, NULL };
    const char *path = "-";
    int c, count = 0, patches = 0;

    start("patch");
    shorten_options(argv, long_options);

    while ((c = next_word(argc, argv, "i:d:p:RNF:lbo:r:Esftucn\1\2")) != -1)
    {
        /* 1 is an operand, unless it came as an option: then there is no word with it. */
        if (c == 1 && optarg)
        {
            if (count == 2)
                goto usage;

            name[count++] = optarg;
            continue;
        }

        switch (c)
        {
            case 'i': path = optarg; break;
            case 'd':
                if (chdir(optarg) != 0)
                    fatal(2, optarg);
                break;
            case 'p': strip = number_arg(optarg, INT_MAX); break;
            case 'R': reverse = 1; break;
            case 'N': forward = 1; break;
            case 'F': max_fuzz = number_arg(optarg, INT_MAX); break;
            case 'l': loose = 1; break;
            case 'b': backup = 1; break;
            case 'o': out_name = optarg; break;
            case 'r': reject_name = optarg; break;
            case 'E': remove_empty = 1; break;
            case 's': silent = 1; break;
            case 'f': force = 1; break;
            case 't': batch = 1; break;
            case 'u':
            case 'c':
            case 'n': break;        /* the format is seen from the patch itself */
            case 1:   dry_run = 1; break;
            case 2:   no_mismatch_backup = 1; break;
            default:  goto usage;
        }
    }

    if (name[1])
        path = name[1];

    int fd = strcmp(path, "-") == 0 ? STDIN_FILENO : open(path, O_RDONLY);

    if (fd < 0 || read_text(&input, fd) != 0)
        fatal(2, path);

    patch_t p;

    for (; next_patch(&p); patches++)
    {
        do_patch(&p, name[0]);
        free_patch(&p);
    }

    if (!patches && input.count > 0)
    {
        fflush(stdout);
        fprintf(stderr, "patch: **** Only garbage was found in the patch input.\n");
        return 2;
    }

    return finish(status);

usage:
    fprintf(stderr, "Usage: patch [-RNlbEsft] [-p n] [-F fuzz] [-d dir] [-i patch] [-o out] [-r rejects]\n"
                    "             [--dry-run] [file [patch]]\n");
    return 2;
}
