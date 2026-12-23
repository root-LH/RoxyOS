#include <ctype.h>
#include <fnmatch.h>
#include <limits.h>
#include <time.h>
#include "batch.h"
#include "walk.h"

/*
 * find [path...] [expression]: walks the trees (default ".") and evaluates
 * the expression, left to right, for every file in them.
 *   -name -iname pattern   the last part of the path matches (* ? [..])
 *   -path -ipath pattern   the whole path does
 *   -type f|d|c|p|s        file, directory, device, pipe, socket (also "f,d")
 *   -size [+-]n[ckMG]      in 512-byte blocks, bytes, KB ..., rounded up
 *   -mtime -mmin [+-]n     changed n days, minutes ago (+ more, - less)
 *   -newer file            changed after file was
 *   -empty  -true  -false
 *   -print  -print0        the path (-print is meant if no action is given)
 *   -exec cmd ... ;        runs cmd, {} is the path; true if it returns 0
 *   -exec cmd ... {} +     once for many paths
 *   -delete                removes it (implies -depth)
 *   -prune                 do not go into this directory
 *   -quit                  stop at once
 *   ! a   a b   a -o b   ( a )     not, and (also -a), or, grouping
 * For the whole walk: -maxdepth n, -mindepth n, -depth (contents first), -xdev.
 */

typedef enum
{
    AND, OR, NOT, TRUE, FALSE, NAME, PATH, TYPE, SIZE, MTIME, MMIN, NEWER, EMPTY,
    PRINT, PRINT0, EXEC, EXEC_MANY, DELETE, PRUNE, QUIT,
} op_t;

typedef struct node
{
    op_t op;
    struct node *left, *right;
    const char *text;       /* pattern, or the types */
    int fold;
    int sign;               /* '+', '-' or 0 */
    long long number, unit;
    char **command;         /* -exec */
    int argc;
    args_t batch;           /* -exec +: what is collected so far */
    struct node *next_batch;
} node_t;

static char **args;                 /* what is left of the expression */
static node_t *batches;             /* the -exec + ones */
static int has_action, depth_first, one_device, status, pruned, finished;
static long max_depth = LONG_MAX, min_depth;
static time_t now;

/* ---- Parsing ------------------------------------------------------ */

static void die(const char *what, const char *arg)
{
    fprintf(stderr, "find: %s%s%s\n", arg ? arg : "", arg ? ": " : "", what);
    exit(1);
}

static node_t *new_node(op_t op, node_t *left, node_t *right)
{
    node_t *n = xrealloc(NULL, sizeof(*n));

    memset(n, 0, sizeof(*n));
    n->op = op;
    n->left = left;
    n->right = right;
    return n;
}

static const char *operand(const char *name)
{
    if (!*args)
        die("needs an argument", name);

    return *args++;
}

/* [+-]n; what follows the digits is returned. */
static const char *parse_count(node_t *n, const char *name, const char *s)
{
    char *end;
    const char *p = s;

    if (*p == '+' || *p == '-')
        n->sign = *p++;

    if (!isdigit((unsigned char)*p))
        die("bad number", name);

    n->number = strtoll(p, &end, 10);
    return end;
}

static node_t *parse_exec(void)
{
    node_t *n = new_node(EXEC, 0, 0);

    n->command = args;

    for (; *args; args++, n->argc++)
    {
        int many = strcmp(*args, "+") == 0 && n->argc > 0 && strcmp(args[-1], "{}") == 0;

        if (!many && strcmp(*args, ";") != 0)
            continue;

        if (n->argc == 0)
            break;

        args++;

        if (many)
        {
            n->op = EXEC_MANY;
            n->argc--;

            if (n->argc == 0)
                die("no command", "-exec");

            for (int i = 0; i < n->argc; i++)
                args_add(&n->batch, n->command[i]);

            n->next_batch = batches;
            batches = n;
        }

        return n;
    }

    die("needs a command and ';' or '{} +'", "-exec");
    return 0;
}

static node_t *parse_or(void);

static node_t *parse_primary(void)
{
    static const struct { const char *name; op_t op; int fold; } tests[] =
    {
        { "-name", NAME, 0 }, { "-iname", NAME, 1 }, { "-path", PATH, 0 }, { "-ipath", PATH, 1 },
        { "-type", TYPE, 0 }, { "-size", SIZE, 0 }, { "-mtime", MTIME, 0 }, { "-mmin", MMIN, 0 },
        { "-newer", NEWER, 0 }, { "-empty", EMPTY, 0 }, { "-true", TRUE, 0 }, { "-false", FALSE, 0 },
        { "-print", PRINT, 0 }, { "-print0", PRINT0, 0 }, { "-exec", EXEC, 0 },
        { "-delete", DELETE, 0 }, { "-prune", PRUNE, 0 }, { "-quit", QUIT, 0 },
        /* Options: they hold for the whole walk and are true here. */
        { "-maxdepth", TRUE, 0 }, { "-mindepth", TRUE, 0 }, { "-depth", TRUE, 0 }, { "-xdev", TRUE, 0 },
    };
    const char *name = *args++;

    if (!name)
        die("the expression ends too early", 0);

    if (strcmp(name, "!") == 0 || strcmp(name, "-not") == 0)
        return new_node(NOT, parse_primary(), 0);

    if (strcmp(name, "(") == 0)
    {
        node_t *n = parse_or();

        if (!*args || strcmp(*args, ")") != 0)
            die("missing )", 0);

        args++;
        return n;
    }

    size_t i = 0;

    while (i < sizeof(tests) / sizeof(tests[0]) && strcmp(tests[i].name, name) != 0)
        i++;

    if (i == sizeof(tests) / sizeof(tests[0]))
        die("unknown test", name);

    if (tests[i].op == EXEC)
    {
        has_action = 1;
        return parse_exec();
    }

    node_t *n = new_node(tests[i].op, 0, 0);

    n->fold = tests[i].fold;

    switch (n->op)
    {
        case NAME:
        case PATH:
            n->text = operand(name);
            break;

        case TYPE:
            n->text = operand(name);

            for (const char *t = n->text; ; t += 2)
            {
                if (!*t || !strchr("fdcpsbl", *t) || (t[1] && t[1] != ','))
                    die("bad type", n->text);
                if (!t[1])
                    break;
            }
            break;

        case SIZE:
        {
            const char *arg = operand(name), *unit = parse_count(n, name, arg);

            switch (*unit)
            {
                case '\0':
                case 'b': n->unit = 512; break;
                case 'c': n->unit = 1; break;
                case 'k': n->unit = 1024; break;
                case 'M': n->unit = 1024 * 1024; break;
                case 'G': n->unit = 1024 * 1024 * 1024; break;
                default:  die("bad size", arg);
            }

            if (*unit && unit[1])
                die("bad size", arg);
            break;
        }

        case MTIME:
        case MMIN:
        {
            const char *arg = operand(name);

            n->unit = n->op == MTIME ? 24 * 60 * 60 : 60;

            if (*parse_count(n, name, arg))
                die("bad number", arg);
            break;
        }

        case NEWER:
        {
            const char *file = operand(name);
            struct stat st;

            if (stat(file, &st) != 0)
                fatal(1, file);

            n->number = st.st_mtime;
            break;
        }

        case TRUE:
            if (strcmp(name, "-maxdepth") == 0)
                max_depth = number_arg(operand(name), LONG_MAX);
            else if (strcmp(name, "-mindepth") == 0)
                min_depth = number_arg(operand(name), LONG_MAX);
            else if (strcmp(name, "-depth") == 0)
                depth_first = 1;
            else if (strcmp(name, "-xdev") == 0)
                one_device = 1;
            break;

        case DELETE:
            depth_first = 1;
            has_action = 1;
            break;

        case PRINT:
        case PRINT0:
            has_action = 1;
            break;

        case QUIT:
        default:
            break;
    }

    return n;
}

static node_t *parse_and(void)
{
    node_t *n = parse_primary();

    while (*args && strcmp(*args, "-o") != 0 && strcmp(*args, "-or") != 0 && strcmp(*args, ")") != 0)
    {
        if (strcmp(*args, "-a") == 0 || strcmp(*args, "-and") == 0)
            args++;

        n = new_node(AND, n, parse_primary());
    }

    return n;
}

static node_t *parse_or(void)
{
    node_t *n = parse_and();

    while (*args && (strcmp(*args, "-o") == 0 || strcmp(*args, "-or") == 0))
    {
        args++;
        n = new_node(OR, n, parse_and());
    }

    return n;
}

/* ---- Evaluating --------------------------------------------------- */

typedef struct
{
    const char *path;
    const struct stat *st;
} file_t;

static void failed(const char *what)
{
    fflush(stdout);
    complain(what);
    status = 1;
}

static int compare_count(const node_t *n, long long value)
{
    return n->sign == '+' ? value > n->number : n->sign == '-' ? value < n->number : value == n->number;
}

static int name_matches(const node_t *n, const char *path)
{
    size_t end = strlen(path);

    while (end > 1 && path[end - 1] == '/')
        end--;

    size_t begin = end;

    while (begin > 0 && path[begin - 1] != '/')
        begin--;

    if (begin == end && end > 0)    /* "/" */
        begin--;

    char *name = xstrdup(path + begin);

    name[end - begin] = '\0';

    int r = fnmatch(n->text, name, n->fold ? FNM_CASEFOLD : 0) == 0;

    free(name);
    return r;
}

static int type_letter(const file_t *f)
{
    switch (f->st->st_mode & S_IFMT)
    {
        case S_IFREG:  return 'f';
        case S_IFDIR:  return 'd';
        case S_IFCHR:  return 'c';
        case S_IFIFO:  return 'p';
        case S_IFSOCK: return 's';
        default:       return 'l';
    }
}

static int is_empty(const file_t *f)
{
    if (S_ISREG(f->st->st_mode))
        return f->st->st_size == 0;

    if (!is_real_dir(f->path, f->st))
        return 0;

    char **names = read_names(f->path);
    int empty = names && !names[0];

    if (!names)
        status = 1;

    for (char **n = names; n && *n; n++)
        free(*n);

    free(names);
    return empty;
}

/* Runs what -exec + has collected. */
static void run_batch(node_t *n)
{
    int st;

    if (n->batch.count == n->argc)
        return;

    st = args_run(&n->batch, 0);

    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
        status = 1;

    args_cut(&n->batch, n->argc);
}

static int run_exec(node_t *n, const file_t *f)
{
    args_t a = { 0, 0, 0, 0 };

    for (int i = 0; i < n->argc; i++)
    {
        char *s = replace_all(n->command[i], "{}", f->path);

        args_add(&a, s);
        free(s);
    }

    int st = args_run(&a, 0);

    args_cut(&a, 0);
    free(a.argv);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int evaluate(node_t *n, const file_t *f)
{
    if (finished)
        return 0;

    switch (n->op)
    {
        case AND:   return evaluate(n->left, f) && evaluate(n->right, f);
        case OR:    return evaluate(n->left, f) || evaluate(n->right, f);
        case NOT:   return !evaluate(n->left, f);
        case TRUE:  return 1;
        case FALSE: return 0;
        case NAME:  return name_matches(n, f->path);
        case PATH:  return fnmatch(n->text, f->path, n->fold ? FNM_CASEFOLD : 0) == 0;
        case TYPE:  return strchr(n->text, type_letter(f)) != NULL;
        case SIZE:  return compare_count(n, ((long long)f->st->st_size + n->unit - 1) / n->unit);
        case MTIME:
        case MMIN:
        {
            long long age = (long long)now - f->st->st_mtime;

            /* Whole days; minutes are compared to the second, as GNU find does. */
            if (n->op == MTIME)
                return compare_count(n, age >= 0 ? age / n->unit : -1);

            long long limit = n->number * n->unit;

            return n->sign == '+' ? age > limit : n->sign == '-' ? age < limit
                                                : age > limit - n->unit && age <= limit;
        }
        case NEWER: return f->st->st_mtime > n->number;
        case EMPTY: return is_empty(f);
        case PRINT: return puts(f->path) >= 0;
        case PRINT0:
            fputs(f->path, stdout);
            putchar('\0');
            return 1;
        case EXEC:  return run_exec(n, f);
        case EXEC_MANY:
            if (!args_fit(&n->batch, strlen(f->path)))
                run_batch(n);

            args_add(&n->batch, f->path);
            return 1;
        case DELETE:
            if (strcmp(f->path, ".") == 0)
                return 1;

            if ((S_ISDIR(f->st->st_mode) ? rmdir(f->path) : unlink(f->path)) != 0)
            {
                failed(f->path);
                return 0;
            }

            return 1;
        case PRUNE:
            pruned = 1;
            return 1;
        case QUIT:
            finished = 1;
            return 0;
    }

    return 0;
}

static void walk(const char *path, long depth, node_t *expr, unsigned long long device)
{
    struct stat st;
    file_t f = { path, &st };

    if (lstat(path, &st) != 0)
    {
        /* Listed but gone by now is no error (/proc is full of that). */
        if (depth == 0 || errno != ENOENT)
            failed(path);

        return;
    }

    if (depth == 0)
        device = st.st_dev;

    pruned = 0;

    if (!depth_first && depth >= min_depth)
        evaluate(expr, &f);

    int enter = !pruned && depth < max_depth && is_real_dir(path, &st) &&
                (!one_device || st.st_dev == device);

    if (enter && !finished)
    {
        char **names = read_names(path);

        if (!names)
            status = 1;

        for (char **n = names; n && *n; n++)
        {
            if (!finished)
            {
                char *child = join_path(path, *n);

                walk(child, depth + 1, expr, device);
                free(child);
            }

            free(*n);
        }

        free(names);
    }

    if (depth_first && depth >= min_depth)
        evaluate(expr, &f);
}

int main(int argc, char **argv)
{
    int first = 1;

    (void)argc;
    start("find");
    now = time(NULL);

    /* The paths come before anything that begins an expression. */
    for (args = argv + 1; *args && **args != '-' && strcmp(*args, "!") != 0 && strcmp(*args, "(") != 0; )
        args++;

    int paths = (int)(args - argv) - first;
    node_t *expr = *args ? parse_or() : new_node(TRUE, 0, 0);

    if (*args)
        die("not expected here", *args);

    if (!has_action)
        expr = new_node(AND, expr, new_node(PRINT, 0, 0));

    if (paths == 0)
        walk(".", 0, expr, 0);

    for (int i = 0; i < paths && !finished; i++)
        walk(argv[first + i], 0, expr, 0);

    for (node_t *n = batches; n; n = n->next_batch)
        run_batch(n);

    return finish(status);
}
