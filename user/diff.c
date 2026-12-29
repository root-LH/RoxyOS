#include <ctype.h>
#include <fnmatch.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>
#include "lines.h"
#include "options.h"
#include "walk.h"

/*
 * diff [options] a b: what to change in a to get b. Exit status 0 if there
 * is nothing, 1 if there is, 2 after an error.
 *   -u, -U n  unified output (what patch likes best) with 3 or n lines around the changes
 *   -c, -C n  the older context output; without either, only the changed lines
 *   -q        only whether files differ; -s says so too if they do not
 *   -r        directories with all that is in them; -N a missing file is an empty one
 *   -x name   leaves out files with that name (a pattern)
 *   -i  upper case = lower case; -b  any blank space = one space, none at the end of a line
 *   -w  no blank space counts; -B  added or removed empty lines do not count
 *   -a  binary files as text; -p  the function a change is in; -L name for the file in the output
 *   -d  the smallest set of changes, even if finding it takes long
 *
 * A directory and a file: the file of that name in the directory. "-" is
 * standard input.
 */

enum { NORMAL, UNIFIED, CONTEXT, BRIEF };

static int style = NORMAL, context = 3;
static int say_same, recursive, new_file, ignore_case, ignore_amount, ignore_space, ignore_blank;
static int as_text, show_function, minimal;
static const char *labels[2];
static const char **excludes;
static int label_count, exclude_count;
static char *switches;          /* the options as given, for the "diff -u a/x b/x" lines */

typedef struct
{
    const char *path;
    int missing;                /* stands for an empty file (-N) */
    struct stat st;
    text_t text;
    line_t *normal;             /* the lines as they are compared (-i, -b, -w) */
    char *normal_data;
    int *class;                 /* the same number for lines that are equal */
    char *changed;              /* line i was deleted / added; [-1] and [count] are 0 */
} file_t;

static file_t file[2];

/* ------------------------------------------------------------------ */
/* Equal lines                                                         */
/* ------------------------------------------------------------------ */

static void normalize(file_t *f)
{
    f->normal_data = NULL;
    f->normal = f->text.line;

    if (!ignore_case && !ignore_amount && !ignore_space)
        return;

    char *out = f->normal_data = xrealloc(NULL, f->text.size + 1);

    f->normal = xrealloc(NULL, (size_t)f->text.count * sizeof(line_t) + 1);

    for (int i = 0; i < f->text.count; i++)
    {
        const char *p = f->text.line[i].p, *end = p + f->text.line[i].len;
        char *start = out;

        if (ignore_space || ignore_amount)
        {
            while (end > p && isspace((unsigned char)end[-1]))
                end--;
        }

        while (p < end)
        {
            unsigned char c = (unsigned char)*p++;

            if ((ignore_space || ignore_amount) && isspace(c))
            {
                while (p < end && isspace((unsigned char)*p))
                    p++;

                if (ignore_space)
                    continue;

                c = ' ';
            }

            *out++ = (char)(ignore_case ? tolower(c) : c);
        }

        f->normal[i] = (line_t){ start, (size_t)(out - start) };
    }
}

/* Numbers the lines of both files. Returns how many different ones there are. */
static int classify(void)
{
    int total = file[0].text.count + file[1].text.count, classes = 0;
    unsigned int buckets = 64;

    while (buckets < (unsigned int)total)
        buckets *= 2;

    int *bucket = xrealloc(NULL, buckets * sizeof(int));
    int *next = xrealloc(NULL, ((size_t)total + 1) * sizeof(int));
    unsigned int *hash = xrealloc(NULL, ((size_t)total + 1) * sizeof(int));
    line_t *sample = xrealloc(NULL, ((size_t)total + 1) * sizeof(line_t));

    memset(bucket, -1, buckets * sizeof(int));

    for (int f = 0; f < 2; f++)
    {
        file[f].class = xrealloc(NULL, ((size_t)file[f].text.count + 1) * sizeof(int));

        for (int i = 0; i < file[f].text.count; i++)
        {
            line_t l = file[f].normal[i];
            unsigned int h = 2166136261u;
            int c;

            for (size_t k = 0; k < l.len; k++)
                h = (h ^ (unsigned char)l.p[k]) * 16777619u;

            int *head = &bucket[(h ^ h >> 15) & (buckets - 1)];

            for (c = *head; c >= 0; c = next[c])
            {
                if (hash[c] == h && sample[c].len == l.len && memcmp(sample[c].p, l.p, l.len) == 0)
                    break;
            }

            if (c < 0)
            {
                c = classes++;
                hash[c] = h;
                sample[c] = l;
                next[c] = *head;
                *head = c;
            }

            file[f].class[i] = c;
        }
    }

    free(bucket);
    free(next);
    free(hash);
    free(sample);
    return classes;
}

/* ------------------------------------------------------------------ */
/* The changes: E. Myers, "An O(ND) Difference Algorithm"              */
/* ------------------------------------------------------------------ */

/* Without the lines that are in one file only: those are changed anyway. */
static int *seq[2], *line_of[2];
static int *ahead, *behind;     /* by diagonal x - y: how far the search from each end has come */
static int cost_limit;

/*
 * A point (*px, *py) that a best way from (x0, y0) to (x1, y1) goes through:
 * where searches from both ends meet. After cost_limit steps without that,
 * the point that is farthest along.
 */
static void find_middle(int x0, int x1, int y0, int y1, int *px, int *py)
{
    const int *a = seq[0], *b = seq[1];
    int low = x0 - y1, high = x1 - y0;                      /* the diagonals there are */
    int start = x0 - y0, goal = x1 - y1;
    int fmin = start, fmax = start, bmin = goal, bmax = goal;
    int odd = (start - goal) & 1;

    ahead[start] = x0;
    behind[goal] = x1;

    for (int cost = 1; ; cost++)
    {
        if (fmin > low)
            ahead[--fmin - 1] = -1;
        else
            fmin++;

        if (fmax < high)
            ahead[++fmax + 1] = -1;
        else
            fmax--;

        for (int d = fmax; d >= fmin; d -= 2)
        {
            int x = ahead[d - 1] < ahead[d + 1] ? ahead[d + 1] : ahead[d - 1] + 1;

            while (x < x1 && x - d < y1 && a[x] == b[x - d])
                x++;

            ahead[d] = x;

            if (odd && bmin <= d && d <= bmax && behind[d] <= x)
            {
                *px = x;
                *py = x - d;
                return;
            }
        }

        if (bmin > low)
            behind[--bmin - 1] = INT_MAX;
        else
            bmin++;

        if (bmax < high)
            behind[++bmax + 1] = INT_MAX;
        else
            bmax--;

        for (int d = bmax; d >= bmin; d -= 2)
        {
            int x = behind[d - 1] < behind[d + 1] ? behind[d - 1] : behind[d + 1] - 1;

            while (x > x0 && x - d > y0 && a[x - 1] == b[x - d - 1])
                x--;

            behind[d] = x;

            if (!odd && fmin <= d && d <= fmax && x <= ahead[d])
            {
                *px = x;
                *py = x - d;
                return;
            }
        }

        if (minimal || cost < cost_limit)
            continue;

        int best_f = -1, fx = x0, best_b = INT_MAX, bx = x1;

        for (int d = fmax; d >= fmin; d -= 2)
        {
            int x = ahead[d] < x1 ? ahead[d] : x1;

            if (x - d > y1)
                x = y1 + d;

            if (2 * x - d > best_f)
            {
                best_f = 2 * x - d;
                fx = x;
            }
        }

        for (int d = bmax; d >= bmin; d -= 2)
        {
            int x = behind[d] > x0 ? behind[d] : x0;

            if (x - d < y0)
                x = y0 + d;

            if (2 * x - d < best_b)
            {
                best_b = 2 * x - d;
                bx = x;
            }
        }

        if (x1 + y1 - best_b < best_f - (x0 + y0))
        {
            *px = fx;
            *py = best_f - fx;
        }
        else
        {
            *px = bx;
            *py = best_b - bx;
        }

        return;
    }
}

/* Marks the changes between lines x0..x1 of the first and y0..y1 of the second. */
static void compare_range(int x0, int x1, int y0, int y1)
{
    for (;;)
    {
        while (x0 < x1 && y0 < y1 && seq[0][x0] == seq[1][y0])
            x0++, y0++;

        while (x0 < x1 && y0 < y1 && seq[0][x1 - 1] == seq[1][y1 - 1])
            x1--, y1--;

        if (x0 == x1 || y0 == y1)
            break;

        int x, y;

        find_middle(x0, x1, y0, y1, &x, &y);
        compare_range(x0, x, y0, y);
        x0 = x;
        y0 = y;
    }

    while (x0 < x1)
        file[0].changed[line_of[0][x0++]] = 1;

    while (y0 < y1)
        file[1].changed[line_of[1][y0++]] = 1;
}

/*
 * A run of changed lines between equal ones can often be moved: adding "b a"
 * after "a" is the same as adding "a b" before it. Moves each run as far down
 * as it goes, joining it with others it meets, but back up to where it
 * stands beside a change of the other file, if it can.
 */
static void shift_changes(file_t *f, const file_t *other)
{
    char *changed = f->changed, *there = other->changed;
    const int *class = f->class;
    int i = 0, j = 0, end = f->text.count;

    for (;;)
    {
        /* i and j: lines that correspond, or the changes before them */
        while (i < end && !changed[i])
        {
            while (there[j++])
                ;
            i++;
        }

        if (i == end)
            return;

        int start = i, length, beside;

        while (changed[++i])
            ;
        while (there[j])
            j++;

        do
        {
            length = i - start;

            while (start > 0 && class[start - 1] == class[i - 1])
            {
                changed[--start] = 1;
                changed[--i] = 0;

                while (changed[start - 1])
                    start--;
                while (there[--j])
                    ;
            }

            beside = there[j - 1] ? i : end;

            while (i != end && class[start] == class[i])
            {
                changed[start++] = 0;
                changed[i++] = 1;

                while (changed[i])
                    i++;
                while (there[++j])
                    beside = i;
            }
        }
        while (length != i - start);

        while (beside < i)
        {
            changed[--start] = 1;
            changed[--i] = 0;

            while (there[--j])
                ;
        }
    }
}

static void find_changes(void)
{
    int classes = classify();
    int *seen = xrealloc(NULL, ((size_t)classes + 1) * sizeof(int));
    int count[2];

    memset(seen, 0, ((size_t)classes + 1) * sizeof(int));

    for (int f = 0; f < 2; f++)
    {
        for (int i = 0; i < file[f].text.count; i++)
            seen[file[f].class[i]] |= 1 << f;
    }

    for (int f = 0; f < 2; f++)
    {
        size_t lines = (size_t)file[f].text.count;

        file[f].changed = xrealloc(NULL, lines + 2);
        memset(file[f].changed++, 0, lines + 2);
        seq[f] = xrealloc(NULL, (lines + 1) * sizeof(int));
        line_of[f] = xrealloc(NULL, (lines + 1) * sizeof(int));
        count[f] = 0;

        for (int i = 0; i < file[f].text.count; i++)
        {
            if (seen[file[f].class[i]] != 3)
            {
                file[f].changed[i] = 1;
                continue;
            }

            seq[f][count[f]] = file[f].class[i];
            line_of[f][count[f]++] = i;
        }
    }

    size_t diagonals = (size_t)count[0] + (size_t)count[1] + 3;
    int *space = xrealloc(NULL, 2 * diagonals * sizeof(int));

    ahead = space + count[1] + 1;
    behind = ahead + diagonals;
    cost_limit = 1024;
    compare_range(0, count[0], 0, count[1]);

    free(space);
    free(seen);

    for (int f = 0; f < 2; f++)
    {
        free(seq[f]);
        free(line_of[f]);
    }

    shift_changes(&file[0], &file[1]);
    shift_changes(&file[1], &file[0]);
}

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

/* Lines from[0]..to[0] of the first file become from[1]..to[1] of the second. */
typedef struct
{
    int from[2], to[2];
    int ignored;                /* only empty lines (-B) */
} change_t;

static change_t *change;
static int change_count;

static int only_blank(const change_t *c)
{
    for (int f = 0; f < 2; f++)
    {
        for (int i = c->from[f]; i < c->to[f]; i++)
        {
            line_t l = file[f].normal[i];

            if (l.len > 1 || (l.len == 1 && *l.p != '\n'))
                return 0;
        }
    }

    return 1;
}

/* Collects the runs of changed lines. Returns whether there are any that count. */
static int make_changes(void)
{
    int a = 0, b = 0, room = 0, found = 0;

    change_count = 0;

    while (a < file[0].text.count || b < file[1].text.count)
    {
        if (!file[0].changed[a] && !file[1].changed[b])
        {
            a++;
            b++;
            continue;
        }

        if (change_count == room)
        {
            room = room ? room * 2 : 64;
            change = xrealloc(change, (size_t)room * sizeof(change_t));
        }

        change_t *c = &change[change_count++];

        c->from[0] = a;
        c->from[1] = b;

        while (file[0].changed[a])
            a++;
        while (file[1].changed[b])
            b++;

        c->to[0] = a;
        c->to[1] = b;
        c->ignored = ignore_blank && only_blank(c);
        found |= !c->ignored;
    }

    return found;
}

static void put_line(const char *mark, int f, int i)
{
    line_t l = file[f].text.line[i];

    fputs(mark, stdout);
    fwrite(l.p, 1, l.len, stdout);

    if (l.p[l.len - 1] != '\n')
        fputs("\n\\ No newline at end of file\n", stdout);
}

/* "3" or "3,5" */
static void put_range(int from, int to)
{
    if (to - from > 1)
        printf("%d,%d", from + 1, to);
    else
        printf("%d", to);
}

static void put_normal(void)
{
    for (int i = 0; i < change_count; i++)
    {
        const change_t *c = &change[i];
        int deleted = c->to[0] > c->from[0], added = c->to[1] > c->from[1];

        if (c->ignored)
            continue;

        put_range(c->from[0], c->to[0]);
        putchar(deleted && added ? 'c' : added ? 'a' : 'd');
        put_range(c->from[1], c->to[1]);
        putchar('\n');

        for (int k = c->from[0]; k < c->to[0]; k++)
            put_line("< ", 0, k);

        if (deleted && added)
            puts("---");

        for (int k = c->from[1]; k < c->to[1]; k++)
            put_line("> ", 1, k);
    }
}

static void put_header(const char *mark, int f)
{
    char date[32];
    time_t when = file[f].missing ? 0 : (time_t)file[f].st.st_mtime;

    if (labels[f])
    {
        printf("%s %s\n", mark, labels[f]);
        return;
    }

    strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", gmtime(&when));
    printf("%s %s\t%s.%09lu +0000\n", mark, file[f].path, date,
           file[f].missing ? 0ul : (unsigned long)file[f].st.st_mtime_nsec);
}

/* The last line before line i that begins like a function (-p) */
static void put_function(int i)
{
    while (--i >= 0)
    {
        line_t l = file[0].text.line[i];

        if (!isalpha((unsigned char)*l.p) && *l.p != '_' && *l.p != '$')
            continue;

        size_t len = l.len < 40 ? l.len : 40;

        while (len > 0 && isspace((unsigned char)l.p[len - 1]))
            len--;

        printf(" %.*s", (int)len, l.p);
        return;
    }
}

static void put_unified_range(int from, int to)
{
    if (to - from == 1)
        printf("%d", to);
    else
        printf("%d,%d", to > from ? from + 1 : from, to - from);
}

static void put_unified(const change_t *c, const change_t *end, const int *from, const int *to)
{
    printf("@@ -");
    put_unified_range(from[0], to[0]);
    printf(" +");
    put_unified_range(from[1], to[1]);
    printf(" @@");

    if (show_function)
        put_function(from[0]);

    putchar('\n');

    for (int i = from[0]; ; c++)
    {
        for (int stop = c < end ? c->from[0] : to[0]; i < stop; i++)
            put_line(" ", 0, i);

        if (c == end)
            break;

        for (; i < c->to[0]; i++)
            put_line("-", 0, i);

        for (int k = c->from[1]; k < c->to[1]; k++)
            put_line("+", 1, k);
    }
}

static void put_context(const change_t *c, const change_t *end, const int *from, const int *to)
{
    printf("***************");

    if (show_function)
        put_function(from[0]);

    for (int f = 0; f < 2; f++)
    {
        int any = 0;

        printf(f == 0 ? "\n*** " : "--- ");
        put_range(from[f], to[f]);
        puts(f == 0 ? " ****" : " ----");

        for (const change_t *k = c; k < end; k++)
            any |= k->to[f] > k->from[f];

        /* The other half shows the same lines. */
        if (!any)
            continue;

        int i = from[f];

        for (const change_t *k = c; ; k++)
        {
            for (int stop = k < end ? k->from[f] : to[f]; i < stop; i++)
                put_line("  ", f, i);

            if (k == end)
                break;

            for (; i < k->to[f]; i++)
                put_line(k->to[!f] > k->from[!f] ? "! " : f == 0 ? "- " : "+ ", f, i);
        }
    }
}

/* Unified or context output: changes that are close to each other in one piece */
static void put_hunks(void)
{
    put_header(style == UNIFIED ? "---" : "***", 0);
    put_header(style == UNIFIED ? "+++" : "---", 1);

    for (int first = 0, next; first < change_count; first = next)
    {
        int counts = !change[first].ignored, from[2], to[2];

        for (next = first + 1; next < change_count; next++)
        {
            /* The lines around two changes touch; one that is ignored has none of its own. */
            int near = change[next].ignored ? context - 1 : 2 * context;

            if (change[next].from[0] - change[next - 1].to[0] > near)
                break;

            counts |= !change[next].ignored;
        }

        if (!counts)
            continue;

        for (int f = 0; f < 2; f++)
        {
            int lines = file[f].text.count;

            from[f] = change[first].from[f] > context ? change[first].from[f] - context : 0;
            to[f] = lines - change[next - 1].to[f] > context ? change[next - 1].to[f] + context : lines;
        }

        if (style == UNIFIED)
            put_unified(change + first, change + next, from, to);
        else
            put_context(change + first, change + next, from, to);
    }
}

/* ------------------------------------------------------------------ */
/* Files and directories                                               */
/* ------------------------------------------------------------------ */

static int trouble(const char *path)
{
    fflush(stdout);
    complain(path);
    return 2;
}

static int load(file_t *f)
{
    memset(&f->text, 0, sizeof(f->text));

    if (f->missing)
        return 0;

    int fd = strcmp(f->path, "-") == 0 ? STDIN_FILENO : open(f->path, O_RDONLY);
    int bad = fd < 0 || read_text(&f->text, fd) != 0;

    if (bad)
        trouble(f->path);

    if (fd > STDIN_FILENO)
        close(fd);

    return bad;
}

/* Compares the two in file[]. in_dirs: found in directories, so the output needs to say which these are. */
static int compare_files(int in_dirs)
{
    const text_t *a = &file[0].text, *b = &file[1].text;
    int differ = 0;

    if (load(&file[0]) != 0 || load(&file[1]) != 0)
    {
        free_text(&file[0].text);
        free_text(&file[1].text);
        return 2;
    }

    if (a->size != b->size || (a->size && memcmp(a->data, b->data, a->size) != 0))
    {
        int binary = !as_text && ((a->size && memchr(a->data, 0, a->size)) || (b->size && memchr(b->data, 0, b->size)));

        if (binary)
        {
            differ = 1;

            if (style != BRIEF)
                printf("Binary files %s and %s differ\n", file[0].path, file[1].path);
        }
        else
        {
            normalize(&file[0]);
            normalize(&file[1]);
            find_changes();
            differ = make_changes();

            if (differ && style != BRIEF)
            {
                if (in_dirs)
                    printf("diff%s %s %s\n", switches, file[0].path, file[1].path);

                if (style == NORMAL)
                    put_normal();
                else
                    put_hunks();
            }

            for (int f = 0; f < 2; f++)
            {
                if (file[f].normal_data)
                    free(file[f].normal);

                free(file[f].normal_data);
                free(file[f].class);
                free(file[f].changed - 1);
            }
        }
    }

    if (differ && style == BRIEF)
        printf("Files %s and %s differ\n", file[0].path, file[1].path);
    else if (!differ && say_same)
        printf("Files %s and %s are identical\n", file[0].path, file[1].path);

    free_text(&file[0].text);
    free_text(&file[1].text);
    return differ;
}

static const char *kind(const struct stat *st)
{
    return S_ISDIR(st->st_mode) ? "directory" :
           S_ISREG(st->st_mode) ? st->st_size ? "regular file" : "regular empty file" :
           S_ISCHR(st->st_mode) ? "character special file" :
           S_ISFIFO(st->st_mode) ? "fifo" : "special file";
}

static int by_name(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The names in a directory, sorted; none (malloc'ed too) if it is missing. NULL after a message */
static char **sorted_names(const char *path, int missing)
{
    if (missing)
        return memset(xrealloc(NULL, sizeof(char *)), 0, sizeof(char *));

    char **names = read_names(path);
    size_t n = 0;

    while (names && names[n])
        n++;

    if (names)
        qsort(names, n, sizeof(char *), by_name);

    return names;
}

static int compare_dirs(const char *a, int no_a, const char *b, int no_b);

/* The entry called name in two directories, or in only one of them */
static int compare_entry(const char *dir_a, int no_a, const char *dir_b, int no_b, const char *name)
{
    for (int i = 0; i < exclude_count; i++)
    {
        if (fnmatch(excludes[i], name, 0) == 0)
            return 0;
    }

    char *path[2] = { join_path(dir_a, name), join_path(dir_b, name) };
    int missing[2] = { no_a, no_b }, status = 0;
    struct stat st[2];

    memset(st, 0, sizeof(st));

    for (int f = 0; f < 2; f++)
    {
        if (!missing[f] && stat(path[f], &st[f]) != 0)
            status = trouble(path[f]);
    }

    int dir[2] = { S_ISDIR(st[0].st_mode), S_ISDIR(st[1].st_mode) };
    int one = no_a || no_b;

    if (status)
        ;
    else if (one && (!new_file || (!recursive && (dir[0] || dir[1]))))
    {
        printf("Only in %s: %s\n", no_a ? dir_b : dir_a, name);
        status = 1;
    }
    else if ((dir[0] || no_a) && (dir[1] || no_b))
    {
        if (!recursive)
            printf("Common subdirectories: %s and %s\n", path[0], path[1]);
        else if ((no_a || is_real_dir(path[0], &st[0])) && (no_b || is_real_dir(path[1], &st[1])))
            status = compare_dirs(path[0], no_a, path[1], no_b);
    }
    else if ((!no_a && !S_ISREG(st[0].st_mode)) || (!no_b && !S_ISREG(st[1].st_mode)))
    {
        /* Reading a device or a pipe could take forever; the same kind is the same thing. */
        if (one || strcmp(kind(&st[0]), kind(&st[1])) != 0)
        {
            const struct stat empty = { .st_mode = S_IFREG };

            printf("File %s is a %s while file %s is a %s\n", path[0], kind(no_a ? &empty : &st[0]),
                   path[1], kind(no_b ? &empty : &st[1]));
            status = 1;
        }
    }
    else
    {
        for (int f = 0; f < 2; f++)
            file[f] = (file_t){ .path = path[f], .missing = missing[f], .st = st[f] };

        status = compare_files(1);
    }

    free(path[0]);
    free(path[1]);
    return status;
}

static int compare_dirs(const char *a, int no_a, const char *b, int no_b)
{
    char **in_a = sorted_names(a, no_a), **in_b = sorted_names(b, no_b);
    int status = in_a && in_b ? 0 : 2;

    for (char **p = in_a, **q = in_b; status != 2 && (*p || *q); )
    {
        int order = !*p ? 1 : !*q ? -1 : strcmp(*p, *q);
        int s = compare_entry(a, order > 0, b, order < 0, order > 0 ? *q : *p);

        /* One that cannot be read does not end it. */
        status = s > status ? s : status;
        p += order <= 0;
        q += order >= 0;

        if (status == 2)
        {
            while (*p || *q)
            {
                order = !*p ? 1 : !*q ? -1 : strcmp(*p, *q);
                compare_entry(a, order > 0, b, order < 0, order > 0 ? *q : *p);
                p += order <= 0;
                q += order >= 0;
            }
        }
    }

    for (int f = 0; f < 2; f++)
    {
        char **names = f ? in_b : in_a;

        for (int i = 0; names && names[i]; i++)
            free(names[i]);

        free(names);
    }

    return status;
}

static int compare_operands(const char *a, const char *b)
{
    const char *path[2] = { a, b };
    struct stat st[2];
    int missing[2] = { 0, 0 }, status = 0;

    memset(st, 0, sizeof(st));

    for (int f = 0; f < 2; f++)
    {
        int bad = strcmp(path[f], "-") == 0 ? fstat(STDIN_FILENO, &st[f]) : stat(path[f], &st[f]);

        if (bad && new_file && errno == ENOENT)
            missing[f] = 1;
        else if (bad)
            status = trouble(path[f]);
    }

    if (status)
        return status;

    if (missing[0] && missing[1])
    {
        errno = ENOENT;
        trouble(a);
        return trouble(b);
    }

    int dir[2] = { S_ISDIR(st[0].st_mode), S_ISDIR(st[1].st_mode) };

    if ((dir[0] || missing[0]) && (dir[1] || missing[1]))
        return compare_dirs(a, missing[0], b, missing[1]);

    for (int f = 0; f < 2; f++)
    {
        if (!dir[f] || missing[!f])
            continue;

        const char *slash = strrchr(path[!f], '/');

        if (strcmp(path[!f], "-") == 0)
        {
            fprintf(stderr, "diff: cannot compare - to a directory\n");
            return 2;
        }

        path[f] = join_path(path[f], slash ? slash + 1 : path[!f]);

        if (stat(path[f], &st[f]) != 0)
        {
            if (!new_file || errno != ENOENT)
                return trouble(path[f]);

            missing[f] = 1;
        }
    }

    for (int f = 0; f < 2; f++)
        file[f] = (file_t){ .path = path[f], .missing = missing[f], .st = st[f] };

    return compare_files(0);
}

int main(int argc, char **argv)
{
    static const long_option_t long_options[] =
    {
        { "unified", 'u', 0 }, { "unified", 'U', 1 }, { "context", 'c', 0 }, { "context", 'C', 1 },
        { "brief", 'q', 0 }, { "report-identical-files", 's', 0 }, { "recursive", 'r', 0 },
        { "new-file", 'N', 0 }, { "exclude", 'x', 1 }, { "ignore-case", 'i', 0 },
        { "ignore-space-change", 'b', 0 }, { "ignore-all-space", 'w', 0 }, { "ignore-blank-lines", 'B', 0 },
        { "text", 'a', 0 }, { "show-c-function", 'p', 0 }, { "label", 'L', 1 }, { "minimal", 'd', 0 },
        { NULL, 0, 0 },
    };
    const char *operand[2] = { NULL, NULL };
    int c, count = 0;

    start("diff");

    char **words = xrealloc(NULL, ((size_t)argc + 1) * sizeof(char *));

    memcpy(words, argv, ((size_t)argc + 1) * sizeof(char *));
    shorten_options(argv, long_options);
    excludes = xrealloc(NULL, (size_t)argc * sizeof(char *));

    while ((c = next_word(argc, argv, "uU:cC:qsrNx:ibwBapL:d")) != -1)
    {
        switch (c)
        {
            case 1:
                if (count == 2)
                    goto usage;
                operand[count++] = optarg;
                break;
            case 'U': context = (int)number_arg(optarg, INT_MAX / 4); /* fall through */
            case 'u': style = UNIFIED; break;
            case 'C': context = (int)number_arg(optarg, INT_MAX / 4); /* fall through */
            case 'c': style = CONTEXT; break;
            case 'q': style = BRIEF; break;
            case 's': say_same = 1; break;
            case 'r': recursive = 1; break;
            case 'N': new_file = 1; break;
            case 'x': excludes[exclude_count++] = optarg; break;
            case 'i': ignore_case = 1; break;
            case 'b': ignore_amount = 1; break;
            case 'w': ignore_space = 1; break;
            case 'B': ignore_blank = 1; break;
            case 'a': as_text = 1; break;
            case 'p': show_function = 1; break;
            case 'd': minimal = 1; break;
            case 'L':
                if (label_count == 2)
                    goto usage;
                labels[label_count++] = optarg;
                break;
            default:  goto usage;
        }
    }

    if (count != 2)
        goto usage;

    if (show_function && style == NORMAL)
        style = CONTEXT;

    /* All words but the operands */
    switches = xstrdup("");

    for (int i = 1; i < argc; i++)
    {
        if (words[i] == operand[0] || words[i] == operand[1])
            continue;

        switches = xrealloc(switches, strlen(switches) + strlen(words[i]) + 2);
        strcat(strcat(switches, " "), words[i]);
    }

    /* finish makes 1 of 0 if the output failed; here that is a kind of 2. */
    int status = compare_operands(operand[0], operand[1]);

    return finish(0) ? 2 : status;

usage:
    fprintf(stderr, "Usage: diff [-ucqsrNibwBapd] [-U lines] [-C lines] [-L label] [-x pattern] <a> <b>\n");
    return 2;
}
