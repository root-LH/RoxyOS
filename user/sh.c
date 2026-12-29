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

#include "sh_parse.h"
#include "sh_expand.h"
#include "sh_test.h"

/*
 * sh: the RoxyOS user shell.
 *
 *   sh                    interactive (line editing, history, job control);
 *                         if standard input is not the console, its lines are
 *                         run as a script
 *   sh -i                 prompt for lines on standard input without line
 *                         editing or job control (telnetd's remote sessions)
 *   sh <file> [args]      run a script; $0 is the file, $1... the args
 *   sh -c "<commands>" [name [args]]
 *   sh -e, -u, -x ...     with the options of set; -n only checks the syntax
 *
 * It is the POSIX shell's language (sh_parse.h reads it, sh_expand.h
 * replaces what is in the words):
 *   'single quotes'    literal text
 *   "double quotes"    text where \" \\ \$ \` $ and ` still count
 *   \c                 c taken literally; at the end of a line: goes on
 *   $NAME ${NAME}      variable; ${NAME-w} ${NAME=w} ${NAME+w} ${NAME?w}
 *                      (also with :), ${#NAME}, ${NAME%p} %% # ##
 *   $? $$ $! $# $0 $1... $@ $*
 *   $(commands) `commands`   their output;  $((expression))   64-bit
 *   *  ?  [abc] [a-z] [!a]   file name patterns; sorted matches, the word
 *                      itself if nothing matches.  ~ is $HOME
 *   NAME=value         sets a variable of the shell; "export NAME" hands it
 *                      to programs; "NAME=value cmd" sets it for cmd only
 *   a | b    a ; b   a && b   a || b   a &   ! a   ( a )   { a; }
 *   if a; then b; elif c; then d; else e; fi
 *   while a; do b; done     until a; do b; done
 *   for NAME [in words]; do a; done
 *   case word in pattern|pattern) a ;; esac
 *   name() { a; }      a function; it gets $1..., local and return
 *   < f  > f  >> f  <> f  2> f  2>&1  >&-      n< for descriptor n (0~9)
 *   << END             the lines up to END are the input; <<- drops tabs
 *                      in front, << 'END' leaves $ and ` alone
 *
 * What there is not: trap, getopts, aliases, bash's [[ ]] and arrays.
 *
 * A program that begins with "#!interpreter" is run by that (the kernel
 * only knows ELF files).
 *
 * Job control (interactive): Ctrl+Z stops the foreground job, Ctrl+C ends
 * it; jobs lists them, fg [%n] continues one in the foreground, bg [%n] in
 * the background.
 *
 * Builtins: see the table builtins[]. Everything else is a program; names
 * without '/' are searched in $PATH (set to /bin at startup if it is not in
 * the environment).
 */

#define LINE_MAX      256       /* of the line editor; scripts have no limit */
#define HISTORY_SIZE  32
#define MAX_PIPE      16
#define MAX_JOBS      16
#define MAX_CALLS     1000      /* functions in functions */

static int interactive = 0;
static int prompting = 0;       /* sh -i */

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

static int prompt_more;         /* the line goes on with an unfinished command */

static void print_prompt(void)
{
    if (prompt_more)
    {
        printf("> ");
        fflush(stdout);
        return;
    }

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
static int line_cancelled;      /* the last read_line() ended with Ctrl+C */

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
    line_cancelled = 0;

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
                line_cancelled = 1;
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
/* Redirections                                                        */
/* ------------------------------------------------------------------ */

/* What the descriptors were before a builtin's or a loop's redirections */
typedef struct
{
    int copy[10];       /* a copy, -1 = was closed, -2 = not changed */
} saved_fds_t;

/* Opens a pipe with text to read from. Returns the descriptor or -1. */
static int open_text(const char *text)
{
    int fds[2];
    int len = (int)strlen(text);

    if (pipe(fds) != 0)
        return -1;

    /* What the pipe cannot hold is written by a process that no one waits for. */
    if (len <= 2048)
        write_all(fds[1], text, len);
    else
    {
        int pid = fork();

        if (pid == 0)
        {
            if (fork() == 0)
            {
                close(fds[0]);
                write_all(fds[1], text, len);
            }

            _exit(0);
        }

        if (pid > 0)
            waitpid(pid, NULL, 0);
    }

    close(fds[1]);
    return fds[0];
}

/* What r's descriptor becomes: a new descriptor, -1 after a message, -2 = close it */
static int open_redirection(const redir_t *r)
{
    int count, fd;

    if (r->kind == R_HERE)
    {
        fd = open_text(expand_string(r->target));

        if (fd < 0)
            fprintf(stderr, "sh: <<: %s\n", strerror(errno));

        return fd;
    }

    char **names = expand_words(r->target, &count);

    if (expand_failed)
        return -1;

    if (count != 1)
    {
        fprintf(stderr, "sh: redirection to %d files\n", count);
        return -1;
    }

    if (r->kind == R_COPY)
    {
        char *end;

        if (strcmp(names[0], "-") == 0)
            return -2;

        long from = strtol(names[0], &end, 10);

        fd = *end || end == names[0] || from < 0 || from > 9 ? -1 : fcntl((int)from, F_DUPFD_CLOEXEC, 0);

        if (fd < 0)
            fprintf(stderr, "sh: %s: bad descriptor\n", names[0]);

        return fd;
    }

    int flags = r->kind == R_IN ? O_RDONLY : r->kind == R_BOTH ? O_RDWR | O_CREAT :
                O_WRONLY | O_CREAT | (r->kind == R_APPEND ? O_APPEND : O_TRUNC);

    fd = open(names[0], flags, 0666);

    if (fd < 0)
        fprintf(stderr, "sh: %s: %s\n", names[0], strerror(errno));

    return fd;
}

/*
 * Applies the redirections to this process, one after the other. With
 * saved, restore_fds() can undo them, also when this returns -1.
 */
static int redirect(const redir_t *r, saved_fds_t *saved)
{
    for (int i = 0; saved && i < 10; i++)
        saved->copy[i] = -2;

    fflush(stdout);

    for (; r; r = r->next)
    {
        if (r->fd > 9)
        {
            fprintf(stderr, "sh: %d: descriptors in redirections are 0 to 9\n", r->fd);
            return -1;
        }

        int fd = open_redirection(r);

        if (fd == -1)
            return -1;

        if (saved && saved->copy[r->fd] == -2)
        {
            int copy = fd == r->fd ? -1 : fcntl(r->fd, F_DUPFD_CLOEXEC, 10);

            if (copy < 0 && fd != r->fd && errno != EBADF)
            {
                fprintf(stderr, "sh: too many redirections inside one another\n");

                if (fd >= 0)
                    close(fd);

                return -1;
            }

            saved->copy[r->fd] = copy;
        }

        if (fd == -2)
            close(r->fd);
        else if (fd != r->fd)
        {
            dup2(fd, r->fd);
            close(fd);
        }
        else
            fcntl(fd, F_SETFD, 0);
    }

    return 0;
}

static void restore_fds(const saved_fds_t *saved)
{
    fflush(stdout);

    for (int fd = 0; fd < 10; fd++)
    {
        if (saved->copy[fd] >= 0)
        {
            dup2(saved->copy[fd], fd);
            close(saved->copy[fd]);
        }
        else if (saved->copy[fd] == -1)
            close(fd);
    }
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
static int interrupted;         /* the last foreground job ended by Ctrl+C or kill, or was stopped */

/* How the last background processes ended, for wait <pid> */
static struct
{
    int pid, status;
} ended[32];
static unsigned int ended_count;

/* Ctrl+C while the shell itself is at work (a loop of builtins, wait, read) */
static volatile int got_sigint;

static void on_sigint(int sig)
{
    (void)sig;
    got_sigint = 1;
}

/* A text that is cut off when it gets too long */
typedef struct
{
    char *buf;
    size_t size;
} text_t;

static void text_add(text_t *t, const char *s)
{
    size_t len = strlen(t->buf);

    snprintf(t->buf + len, t->size - len, "%s", s);
}

/* Roughly what was typed */
static void describe(text_t *t, const node_t *n, int piped)
{
    static const char *const starts[] =
    {
        [N_IF] = "if", [N_WHILE] = "while", [N_UNTIL] = "until", [N_FOR] = "for", [N_CASE] = "case",
    };

    switch (n->kind)
    {
        case N_SIMPLE:
            for (const word_t *w = n->words; w; w = w->next)
            {
                for (const part_t *p = w->parts; p; p = p->next)
                {
                    text_add(t, p->kind == P_VAR ? "$" : p->kind == P_TEXT ? "" : "$(...)");
                    text_add(t, p->text ? p->text : "");
                }

                if (w->next)
                    text_add(t, " ");
            }
            break;

        case N_PIPE:
            describe(t, n->a, 1);
            return;

        case N_NOT:
            text_add(t, "! ");
            describe(t, n->a, 0);
            break;

        case N_AND:
        case N_OR:
            describe(t, n->a, 0);
            text_add(t, n->kind == N_AND ? " && " : " || ");
            describe(t, n->b, 0);
            break;

        case N_LIST:
            for (const node_t *c = n->a; c; c = c->next)
            {
                describe(t, c, 0);
                text_add(t, c->next ? "; " : "");
            }
            break;

        case N_SUBSHELL:
        case N_GROUP:
            text_add(t, n->kind == N_GROUP ? "{ " : "(");
            describe(t, n->a, 0);
            text_add(t, n->kind == N_GROUP ? "; }" : ")");
            break;

        default:
            text_add(t, n->kind < N_CASE + 1 && n->kind >= N_IF ? starts[n->kind] : n->name ? n->name : "");
            text_add(t, " ...");
            break;
    }

    if (piped && n->next)
    {
        text_add(t, " | ");
        describe(t, n->next, 1);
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
    if (!interactive && !prompting)
        return;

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
            ended[ended_count % 32].pid = pid;
            ended[ended_count++ % 32].status = status;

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

        if (pid < 0 && errno == EINTR)
            continue;

        if (pid < 0)
            break;

        if (WIFSTOPPED(status))
            stop_sig = WSTOPSIG(status);

        job_event(pid, status);
    }

    tcsetpgrp(shell_pid);
    job->foreground = 0;

    if (job->stopped)
    {
        /* The terminal echoed ^Z and no newline (as on Linux). */
        if (stop_sig == SIGTSTP)
            putchar('\n');

        job_print(j, "Stopped");
        interrupted = 1;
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
    const char *dir = argc > 1 ? argv[1] : var_get("HOME");
    char cwd[PATH_MAX], now[PATH_MAX];
    int back = dir && strcmp(dir, "-") == 0;

    if (back)
        dir = var_get("OLDPWD");

    if (!dir || !*dir)
        dir = "/";

    char *old = getcwd(cwd, sizeof(cwd));

    if (chdir(dir) != 0)
    {
        fprintf(stderr, "cd: %s: %s\n", dir, strerror(errno));
        return 1;
    }

    if (old)
        var_set("OLDPWD", old);

    if (getcwd(now, sizeof(now)))
    {
        var_set("PWD", now);

        if (back)
            printf("%s\n", now);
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

    for (int j = 0; interactive && j < MAX_JOBS; j++)
        stopped |= jobs[j].used && jobs[j].stopped;

    /* Stopped jobs would be hung up (SIGHUP) when the shell is gone: warn once. */
    if (stopped && !warned)
    {
        warned = 1;
        fprintf(stderr, "There are stopped jobs.\n");
        return 1;
    }

    fflush(stdout);
    exit((argc > 1 ? atoi(argv[1]) : last_status) & 0xFF);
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

        if (pgids || !interactive)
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

/* Waits for one background process or job (its last process). */
static int wait_for(const char *arg)
{
    int pid = atoi(arg), status;

    if (arg[0] == '%')
    {
        int j = job_find(2, (char *[]){ "wait", (char *)arg, NULL }, "wait");

        if (j < 0)
            return 127;

        pid = jobs[j].pids[jobs[j].count - 1];
    }

    for (;;)
    {
        for (unsigned int i = ended_count; i > 0 && i + 32 > ended_count; i--)
        {
            if (ended[(i - 1) % 32].pid == pid)
                return WEXITCODE(ended[(i - 1) % 32].status);
        }

        int got = waitpid(-1, &status, WUNTRACED);

        if (got < 0)
            return errno == EINTR ? 130 : 127;

        if (!job_event(got, status) && got == pid && !WIFSTOPPED(status))
            return WEXITCODE(status);
    }
}

/*
 * wait: until every running background job has ended (stopped ones are
 * skipped). wait <pid | %n>...: for these; the exit code is the last one's.
 */
static int builtin_wait(int argc, char **argv)
{
    int code = 0;

    for (int i = 1; i < argc; i++)
        code = wait_for(argv[i]);

    if (argc > 1)
        return code;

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

/* Sets the variable of "NAME=value"; 0 if arg does not have that form. */
static int assign(const char *arg)
{
    const char *eq = strchr(arg, '=');

    if (!eq || !is_name(arg, (size_t)(eq - arg)))
        return 0;

    char *name = copy_string(arg);

    name[eq - arg] = '\0';
    var_set(name, eq + 1);
    free(name);
    return 1;
}

/* The name in "NAME" or "NAME=value", in work; NULL after a message */
static char *declared_name(const char *who, const char *arg)
{
    size_t len = strcspn(arg, "=");

    if (!is_name(arg, len))
    {
        fprintf(stderr, "%s: %s: not a valid name\n", who, arg);
        return NULL;
    }

    return arena_copy(&work, arg, len);
}

/* Prints NAME='value' so that the shell can read it again. */
static void print_var(const char *before, const var_t *v)
{
    printf("%s%s='", before, v->name);

    for (const char *s = v->value; *s; s++)
    {
        if (*s == '\'')
            printf("'\\''");
        else
            putchar(*s);
    }

    printf("'\n");
}

static int compare_vars(const void *a, const void *b)
{
    return strcmp((*(var_t *const *)a)->name, (*(var_t *const *)b)->name);
}

static void list_vars(const char *before, int exported_only)
{
    size_t n = 0;
    var_t **list = NULL;

    for (int i = 0; i < VAR_BUCKETS; i++)
    {
        for (var_t *v = vars[i]; v; v = v->next)
        {
            if (!v->value || (exported_only && !v->exported))
                continue;

            if (n % 64 == 0)
                list = xrealloc(list, (n + 64) * sizeof(var_t *));

            list[n++] = v;
        }
    }

    if (n)
        qsort(list, n, sizeof(var_t *), compare_vars);

    for (size_t i = 0; i < n; i++)
        print_var(before, list[i]);

    free(list);
}

/* export NAME[=value]...: programs get the variable. No arguments: lists them. */
static int builtin_export(int argc, char **argv)
{
    int status = 0;

    if (argc == 1 || strcmp(argv[1], "-p") == 0)
    {
        list_vars("export ", 1);
        return 0;
    }

    for (int i = 1; i < argc; i++)
    {
        char *name = declared_name("export", argv[i]);

        if (!name)
        {
            status = 1;
            continue;
        }

        assign(argv[i]);
        var_make(name)->exported = 1;
    }

    return status;
}

/* A function; its tree stays in memory for good. */
typedef struct function
{
    struct function *next;
    node_t *body;
    char name[];
} function_t;

static function_t *functions;
static int functions_defined;       /* counts definitions, see run_next() */

static function_t **function_slot(const char *name)
{
    function_t **f = &functions;

    while (*f && strcmp((*f)->name, name) != 0)
        f = &(*f)->next;

    return f;
}

static void define_function(const char *name, node_t *body)
{
    function_t **f = function_slot(name);

    if (!*f)
    {
        *f = xrealloc(NULL, sizeof(function_t) + strlen(name) + 1);
        (*f)->next = NULL;
        strcpy((*f)->name, name);
    }

    (*f)->body = body;
    functions_defined++;
}

/* unset [-v] NAME... , unset -f function... */
static int builtin_unset(int argc, char **argv)
{
    int function = argc > 1 && strcmp(argv[1], "-f") == 0;

    for (int i = argc > 1 && (function || strcmp(argv[1], "-v") == 0) ? 2 : 1; i < argc; i++)
    {
        function_t **slot = function_slot(argv[i]), *f = *slot;

        if (!function)
            var_unset(argv[i]);
        else if (f)
        {
            *slot = f->next;
            free(f);
        }
    }

    return 0;
}

/* ---- For scripts --------------------------------------------------- */

/* Why the commands that follow are passed over */
static enum
{
    L_NONE,
    L_BREAK,        /* leave_count loops */
    L_CONTINUE,
    L_RETURN,
    L_STOP,         /* all of them: Ctrl+C, a word that cannot be expanded */
} leaving;

static int leave_count;
static int loop_depth, call_depth;
static saved_t **locals;        /* what the running function's local variables hide */
static char **own_params;       /* params, if set made them (one malloc) */

static int builtin_true(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 0;
}

static int builtin_false(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 1;
}

/* As /bin/echo, without starting a program */
static int builtin_echo(int argc, char **argv)
{
    int first = argc > 1 && strcmp(argv[1], "-n") == 0 ? 2 : 1;

    for (int i = first; i < argc; i++)
        printf("%s%s", argv[i], i + 1 < argc ? " " : "");

    if (first == 1)
        putchar('\n');

    return 0;
}

/* break [n], continue [n] */
static int builtin_break(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 1;

    if (n < 1)
    {
        fprintf(stderr, "%s: %s: bad number\n", argv[0], argv[1]);
        return 1;
    }

    if (loop_depth > 0)
    {
        leaving = argv[0][0] == 'b' ? L_BREAK : L_CONTINUE;
        leave_count = n < loop_depth ? n : loop_depth;
    }

    return 0;
}

static int builtin_return(int argc, char **argv)
{
    leaving = L_RETURN;
    return argc > 1 ? atoi(argv[1]) & 0xFF : last_status;
}

static int builtin_shift(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 1;

    if (n < 0 || n > param_count)
        return 1;

    params += n;
    param_count -= n;
    return 0;
}

static int builtin_local(int argc, char **argv)
{
    if (!locals)
    {
        fprintf(stderr, "local: not in a function\n");
        return 1;
    }

    for (int i = 1; i < argc; i++)
    {
        char *name = declared_name("local", argv[i]);

        if (!name)
            return 1;

        saved_t *s = *locals;

        while (s && strcmp(s->name, name) != 0)
            s = s->next;

        if (!s)
        {
            save_var(locals, name);

            if (!strchr(argv[i], '='))
                var_unset(name);
        }

        assign(argv[i]);
    }

    return 0;
}

/* $1... = args, copied into one block of memory */
static void set_params(char **args, int count)
{
    size_t size = ((size_t)count + 1) * sizeof(char *);

    for (int i = 0; i < count; i++)
        size += strlen(args[i]) + 1;

    char **list = xrealloc(NULL, size);
    char *text = (char *)(list + count + 1);

    for (int i = 0; i < count; i++)
    {
        list[i] = strcpy(text, args[i]);
        text += strlen(text) + 1;
    }

    list[count] = NULL;
    free(own_params);
    params = own_params = list;
    param_count = count;
}

/* -e, +x and the like. Returns 0 if arg is not of that kind. */
static int set_option(const char *arg)
{
    int on = arg[0] == '-';

    if ((arg[0] != '-' && arg[0] != '+') || !arg[1] || arg[strspn(arg + 1, "eunx") + 1])
        return 0;

    for (arg++; *arg; arg++)
        *(*arg == 'e' ? &opt_errexit : *arg == 'u' ? &opt_nounset : *arg == 'n' ? &opt_noexec : &opt_trace) = on;

    return 1;
}

/*
 * set -e  the shell ends when a command fails (not in a condition)
 *     -u  a variable that is not set is an error
 *     -n  commands are read, but not run (sh -n script: checks it)
 *     -x  shows each command; + instead of - turns them off
 *     [--] args...   sets $1...;  no arguments: lists the variables
 */
static int builtin_set(int argc, char **argv)
{
    int i = 1;

    if (argc == 1)
        list_vars("", 0);

    while (i < argc && set_option(argv[i]))
        i++;

    if (i < argc && strcmp(argv[i], "--") == 0)
        set_params(argv + i + 1, argc - i - 1);
    else if (i < argc && argv[i][0] == '-' && argv[i][1])
    {
        fprintf(stderr, "set: %s: unknown option\n", argv[i]);
        return 2;
    }
    else if (i < argc)
        set_params(argv + i, argc - i);

    return 0;
}

/*
 * read [-r] [-p prompt] [NAME...]: a line of standard input, split at $IFS;
 * the last variable gets the rest. Without -r a \ makes the next character
 * a plain one, or joins the next line. 1 at the end of the input.
 */
static int builtin_read(int argc, char **argv)
{
    static char *reply[] = { "REPLY", NULL };
    int raw = 0, i = 1, status = 0;

    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++)
    {
        if (strcmp(argv[i], "-r") == 0)
            raw = 1;
        else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
        {
            fprintf(stderr, "%s", argv[++i]);
            fflush(stderr);
        }
        else
        {
            fprintf(stderr, "usage: read [-r] [-p prompt] [NAME...]\n");
            return 2;
        }
    }

    char **names = i < argc ? argv + i : reply;

    for (int k = 0; names[k]; k++)
    {
        if (!is_name(names[k], strlen(names[k])))
        {
            fprintf(stderr, "read: %s: not a valid name\n", names[k]);
            return 2;
        }
    }

    /* Byte by byte: what follows the line is for the next command. */
    expand_t line = { .mode = E_STRING };

    for (int escaped = 0;;)
    {
        char c;
        int n = (int)read(STDIN_FILENO, &c, 1);

        if (n < 0 && errno == EINTR && !got_sigint)
            continue;

        if (n <= 0)
        {
            status = 1;
            break;
        }

        if (c == '\n' && !escaped)
            break;

        if (c == '\\' && !escaped && !raw)
        {
            escaped = 1;
            continue;
        }

        if (c && !(c == '\n' && escaped))
            put(&line, c, escaped);

        escaped = 0;
    }

    const char *ifs = var_get("IFS");

    if (!ifs)
        ifs = " \t\n";

#define SEPARATES(k) (!line.quoted[k] && strchr(ifs, line.text[k]) != NULL)
#define IS_SPACE(k)  (SEPARATES(k) && strchr(" \t\n", line.text[k]) != NULL)
    size_t pos = 0;
    char *separators = copy_string(ifs);

    ifs = separators;           /* IFS itself may be one of the names */

    for (; names[0]; names++)
    {
        while (pos < line.len && IS_SPACE(pos))
            pos++;

        size_t start = pos, end;

        while (pos < line.len && !SEPARATES(pos))
            pos++;

        end = pos;

        while (pos < line.len && IS_SPACE(pos))
            pos++;

        if (pos < line.len && SEPARATES(pos))
            pos++;

        /* The last one takes all, if there is more than its own field. */
        if (!names[1] && names != reply)
        {
            size_t rest = pos;

            while (rest < line.len && IS_SPACE(rest))
                rest++;

            if (rest < line.len)
            {
                end = line.len;

                while (end > start && IS_SPACE(end - 1))
                    end--;
            }
        }
        else if (names == reply)
            start = 0, end = line.len;

        var_set(names[0], line.len ? arena_copy(&work, line.text + start, end - start) : "");
    }
#undef SEPARATES
#undef IS_SPACE

    free(separators);
    free(line.text);
    free(line.quoted);
    return status;
}

static int builtin_eval(int argc, char **argv);
static int builtin_source(int argc, char **argv);
static int builtin_command(int argc, char **argv);

static int builtin_help(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    printf("RoxyOS shell. Builtins: cd [dir]  pwd  exit [code]  history  help  exec  command -v\n"
           "  jobs [-l]  fg [%%n]  bg [%%n]  wait [pid]   (Ctrl+Z stops the foreground job)\n"
           "  export NAME=value  unset NAME  set [-eux] [args]  shift  read NAME  eval  . file\n"
           "  echo  printf  test / [  true  false  break  continue  return  local\n"
           "Programs (ls /bin): ls cat cp mv rm mkdir rmdir touch stat hexdump wc grep sed awk\n"
           "  head tail more cmp edit ps kill free df uptime date lspci clear\n"
           "  sort uniq cut tr tee find xargs basename dirname seq env id uname du\n"
           "  diff patch tar gzip gunzip zcat md5sum sha256sum sleep reboot shutdown sh ...\n"
           "Develop: edit x.c; tcc x.c -o x; make x; tcc x.c 2>&1 | more\n"
           "         cd /usr/src; make check   (rebuild libc and tcc itself)\n"
           "Syntax: 'quoted' \"quoted $?\" \\c   a | b   < in  > out  >> out  2> err  2>&1  << END\n"
           "        a ; b   a && b   a || b   a &   ! a   ( a )   { a; }   * ? [a-z] (file names)\n"
           "        NAME=value  $NAME ${NAME:-word}  $1 $@ $# $?  $(command)  $((1 + 2))\n"
           "        if a; then b; else c; fi    while a; do b; done    for x in a b; do c; done\n"
           "        case $x in a*) b ;; esac    name() { a; }\n"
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
    { "set",     builtin_set     },
    { "shift",   builtin_shift   },
    { "read",    builtin_read    },
    { "eval",    builtin_eval    },
    { ".",       builtin_source  },
    { "source",  builtin_source  },
    { "command", builtin_command },
    { "exec",    builtin_true    },     /* run_simple() */
    { "echo",    builtin_echo    },
    { "printf",  builtin_printf  },
    { "test",    builtin_test    },
    { "[",       builtin_test    },
    { ":",       builtin_true    },
    { "true",    builtin_true    },
    { "false",   builtin_false   },
    { "break",   builtin_break   },
    { "continue", builtin_break  },
    { "return",  builtin_return  },
    { "local",   builtin_local   },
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

/* These end a word and begin a new command, but for < and >. */
static int is_special(char c)
{
    return c && strchr("|&;<>()", c) != NULL;
}

static int is_space(char c)
{
    return is_blank(c) || c == '\n' || c == '\r';
}

/* Words a command follows */
static int is_leading_word(const char *word)
{
    static const char *const words[] = { "if", "then", "elif", "else", "while", "until", "do", "{", "!", "exec" };

    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
    {
        if (strcmp(word, words[i]) == 0)
            return 1;
    }

    return 0;
}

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

    for (function_t *f = functions; f; f = f->next)
    {
        if (strncmp(f->name, prefix, (size_t)plen) == 0)
            cand_add(f->name, (int)strlen(f->name), 0);
    }

    const char *path = var_get("PATH");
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

    for (int i = 0; i < VAR_BUCKETS; i++)
    {
        for (var_t *v = vars[i]; v; v = v->next)
        {
            if (strncmp(v->name, prefix, (size_t)plen) == 0)
                cand_add(v->name, (int)strlen(v->name), 0);
        }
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

        if (quote == 0 && (is_space(c) || is_special(c) || strchr("'\"\\$#*?[`~", c)))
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
                word[wlen] = '\0';

                if (word_command && !assignment && !is_leading_word(word))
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

/* ------------------------------------------------------------------ */
/* Running commands                                                    */
/* ------------------------------------------------------------------ */

static int conditions;          /* > 0: a failure is an answer here, set -e does not count */
static int output_status;       /* exit code of the last $(...) */

static void run(node_t *n, int last);

/* A new process of the shell: no console, no jobs to look after. */
static void become_child(int stoppable)
{
    if (interactive)
    {
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);

        if (stoppable)
            signal(SIGTSTP, SIG_DFL);
    }

    interactive = prompting = 0;
    loop_depth = 0;
}

static char *command_output(node_t *commands)
{
    size_t len = 0, room = 256;
    char *out = xrealloc(NULL, room);
    int fds[2], pid, n, status = 0;

    output_status = 0;
    out[0] = '\0';

    if (!commands)
        return out;

    fflush(stdout);

    if (pipe(fds) != 0 || (pid = fork()) < 0)
    {
        fprintf(stderr, "sh: $(...): %s\n", strerror(errno));
        expand_failed = 1;
        return out;
    }

    if (pid == 0)
    {
        /* The shell waits for its output: Ctrl+Z must not stop it. */
        become_child(0);
        close(fds[0]);

        if (fds[1] != STDOUT_FILENO)
        {
            dup2(fds[1], STDOUT_FILENO);
            close(fds[1]);
        }

        run(commands, 1);
        fflush(stdout);
        exit(last_status);
    }

    close(fds[1]);

    while ((n = (int)read(fds[0], out + len, room - len - 1)) > 0 || (n < 0 && errno == EINTR))
    {
        if (n > 0)
            len += (size_t)n;

        if (room - len < 2)
            out = xrealloc(out, room *= 2);
    }

    close(fds[0]);

    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;

    output_status = WEXITCODE(status);

    /* A string cannot hold '\0'. */
    size_t kept = 0;

    for (size_t i = 0; i < len; i++)
    {
        if (out[i])
            out[kept++] = out[i];
    }

    while (kept > 0 && out[kept - 1] == '\n')
        kept--;

    out[kept] = '\0';
    return out;
}

/* Where name is in $PATH: path[PATH_MAX]. Returns 0 if nowhere. */
static int find_program(const char *name, char *path)
{
    const char *dirs = var_get("PATH");
    struct stat st;

    if (strchr(name, '/'))
        dirs = "";

    while (dirs)
    {
        size_t len = strcspn(dirs, ":");

        if ((size_t)snprintf(path, PATH_MAX, "%.*s%s%s", (int)len, dirs, len ? "/" : "", name) < PATH_MAX &&
            stat(path, &st) == 0 && S_ISREG(st.st_mode))
            return 1;

        dirs = dirs[len] ? dirs + len + 1 : NULL;
    }

    return 0;
}

/* Runs a script that begins with #!interpreter [argument]. Returns if it is none. */
static void exec_script(char **argv)
{
    char path[PATH_MAX], first[128];
    int argc = 0, n = 0;

    if (!find_program(argv[0], path))
        return;

    int fd = open(path, O_RDONLY);
    int len = fd < 0 ? 0 : (int)read(fd, first, sizeof(first) - 1);

    if (fd >= 0)
        close(fd);

    errno = ENOEXEC;

    if (len < 3 || first[0] != '#' || first[1] != '!')
        return;

    first[len] = '\0';
    first[strcspn(first, "\r\n")] = '\0';

    while (argv[argc])
        argc++;

    char **list = arena_alloc(&work, ((size_t)argc + 3) * sizeof(char *));
    char *interpreter = first + 2 + strspn(first + 2, " \t");
    char *argument = interpreter + strcspn(interpreter, " \t");

    if (*argument)
        *argument++ = '\0';

    argument += strspn(argument, " \t");
    list[n++] = interpreter;

    if (*argument)
        list[n++] = argument;

    list[n++] = path;
    memcpy(list + n, argv + 1, (size_t)argc * sizeof(char *));
    execv(interpreter, list);
    fprintf(stderr, "sh: %s: %s: %s\n", path, interpreter, strerror(errno));
    exit(126);
}

/* This process becomes the program. */
static void exec_program(char **argv) __attribute__((noreturn));

static void exec_program(char **argv)
{
    fflush(stdout);
    export_environment();
    execvp(argv[0], argv);

    if (errno == ENOEXEC)
        exec_script(argv);

    if (errno == ENOENT)
        fprintf(stderr, "sh: %s: command not found\n", argv[0]);
    else
        fprintf(stderr, "sh: %s: %s\n", argv[0], strerror(errno));

    exit(errno == ENOENT ? 127 : 126);
}

/* The A=1 B=2 before a command. With saved, what they were goes there. */
static void set_assigned(const node_t *n, int exported, saved_t **saved)
{
    for (const word_t *w = n->assigns; w && !expand_failed; w = w->next)
    {
        char *value = expand_string(w);

        if (expand_failed)
            break;

        if (saved)
            save_var(saved, w->name);

        var_set(w->name, value);

        if (exported)
            var_make(w->name)->exported = 1;
    }
}

/* The program of the simple command n, in its own process */
static void become_program(const node_t *n, char **argv) __attribute__((noreturn));

static void become_program(const node_t *n, char **argv)
{
    if (redirect(n->redirs, NULL) != 0)
        exit(1);

    set_assigned(n, 1, NULL);

    if (expand_failed)
        exit(2);

    exec_program(argv);
}

/*
 * Starts first, or with piped all the commands from there on, each in its
 * own process, and waits for them unless background. argv: first is a
 * program, and these are its arguments.
 */
static void launch(node_t *first, int piped, char **argv, int background)
{
    int pids[MAX_PIPE];
    int started = 0, pgid = 0, prev_read = -1, count = 1;

    for (node_t *n = first; piped && n->next; n = n->next)
        count++;

    if (count > MAX_PIPE)
    {
        fprintf(stderr, "sh: pipeline too long\n");
        last_status = 2;
        return;
    }

    if (background)
        reap_jobs();

    fflush(stdout);

    for (node_t *n = first; started < count; n = n->next)
    {
        int fds[2] = { -1, -1 };

        if (started + 1 < count && pipe(fds) != 0)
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
            else if (background && started == 0)
            {
                /* The input is for the script, not for what runs beside it. */
                int null = open("/dev/null", O_RDONLY);

                if (null > 0)
                {
                    dup2(null, STDIN_FILENO);
                    close(null);
                }
            }

            become_child(1);

            if (prev_read >= 0)
            {
                dup2(prev_read, STDIN_FILENO);
                close(prev_read);
            }

            if (fds[1] >= 0)
            {
                close(fds[0]);
                dup2(fds[1], STDOUT_FILENO);
                close(fds[1]);
            }

            if (argv)
                become_program(n, argv);

            run(n, 1);
            fflush(stdout);
            exit(last_status);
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

    last_status = 1;

    if (started == 0)
        return;

    if (background)
        last_background = pids[started - 1];

    int j = background || interactive ? job_new() : -1;

    if (j >= 0)
    {
        job_t *job = &jobs[j];
        text_t text = { job->text, sizeof(job->text) };

        job->pgid = pgid ? pgid : pids[0];
        job->count = job->remaining = started;
        memcpy(job->pids, pids, sizeof(int) * (size_t)started);

        for (int i = 0; argv && argv[i]; i++)
        {
            text_add(&text, i ? " " : "");
            text_add(&text, argv[i]);
        }

        if (!argv)
            describe(&text, first, piped);

        if (!background)
        {
            last_status = job_wait(j);

            /* Ctrl+C ends the whole line, Ctrl+Z the loop around the job. */
            if (interrupted && (WIFSIGNALED(jobs[j].status) || loop_depth > 0))
                leaving = L_STOP;

            return;
        }

        current_job = j;
    }

    if (background)
    {
        /* Without a job slot the processes still run and are reaped as strays. */
        if (interactive || prompting)
        {
            printf(j >= 0 ? "[%d] " : "[?] ", j + 1);
            printf("%d\n", pids[started - 1]);
        }

        last_status = 0;
        return;
    }

    /* Not interactive, or no job slot: wait here (a stop is continued). */
    if (interactive)
        tcsetpgrp(pgid);

    for (int i = 0; i < started; i++)
    {
        int code = 0, r;

        while ((r = waitpid(pids[i], &code, interactive ? WUNTRACED : 0)) < 0 ? errno == EINTR : WIFSTOPPED(code))
        {
            if (r < 0)
                continue;

            fprintf(stderr, "sh: no free job slot to stop it in\n");
            kill(pids[i], SIGCONT);
        }

        if (i == started - 1)
            last_status = WEXITCODE(code);
    }

    if (interactive)
        tcsetpgrp(shell_pid);
}

static void call_function(node_t *body, char **argv, int argc, int last)
{
    char **old_params = params, **old_own = own_params;
    int old_count = param_count, old_loop = loop_depth;
    saved_t *hidden = NULL, **old_locals = locals;

    if (call_depth == MAX_CALLS)
    {
        fprintf(stderr, "sh: %s: functions nested too deeply\n", argv[0]);
        last_status = 2;
        leaving = L_STOP;
        return;
    }

    call_depth++;
    params = argv + 1;
    param_count = argc - 1;
    own_params = NULL;
    locals = &hidden;
    loop_depth = 0;

    run(body, last);

    if (leaving == L_RETURN)
        leaving = L_NONE;

    restore_vars(&hidden);
    free(own_params);
    params = old_params;
    param_count = old_count;
    own_params = old_own;
    locals = old_locals;
    loop_depth = old_loop;
    call_depth--;
}

/* set -x */
static void trace(const node_t *n, char **argv)
{
    fflush(stdout);
    fprintf(stderr, "+");

    for (const word_t *w = n->assigns; w; w = w->next)
        fprintf(stderr, " %s=...", w->name);

    for (; *argv; argv++)
        fprintf(stderr, " %s", *argv);

    fprintf(stderr, "\n");
}

/* kill %n: the job's process group (/bin/kill takes -pgid). */
static int replace_jobs(char **argv)
{
    for (int i = 1; argv[i]; i++)
    {
        if (argv[i][0] != '%')
            continue;

        int j = job_find(2, (char *[]){ "kill", argv[i], 0 }, "kill");

        if (j < 0)
            return -1;

        char *group = arena_alloc(&work, 16);

        snprintf(group, 16, "-%d", jobs[j].pgid);
        argv[i] = group;
    }

    return 0;
}

static void run_simple(node_t *n, int last)
{
    int argc;

    output_status = 0;

    char **argv = expand_words(n->words, &argc);

    if (expand_failed)
        return;

    if (opt_trace)
        trace(n, argv);

    /* "command name" is name without the functions; "exec name" is not started, but taken over by it. */
    int direct = argc > 1 && strcmp(argv[0], "command") == 0 && argv[1][0] != '-';
    int replace = argc > 1 && strcmp(argv[direct], "exec") == 0;

    argv += direct + replace;
    argc -= direct + replace;

    function_t *f = argc && !direct && !replace ? *function_slot(argv[0]) : NULL;
    const builtin_t *b = argc && !f && !replace ? find_builtin(argv[0]) : NULL;

    if (argc && !f && !b)
    {
        if (strcmp(argv[0], "kill") == 0 && replace_jobs(argv) != 0)
        {
            last_status = 1;
            return;
        }

        if (replace || (last && !interactive))
        {
            if (interactive)
            {
                become_child(1);
                tcsetpgrp(shell_pid);
            }

            become_program(n, argv);
        }

        launch(n, 0, argv, 0);
        return;
    }

    /* The shell's own work: afterwards all is as before, but for "exec > file" and "A=1". */
    int keep = argc && b && strcmp(argv[0], "exec") == 0;
    saved_fds_t fds;
    saved_t *hidden = NULL;

    if (n->redirs && redirect(n->redirs, keep ? NULL : &fds) != 0)
        last_status = 1;
    else
    {
        set_assigned(n, argc != 0, argc ? &hidden : NULL);

        if (expand_failed)
            ;
        else if (!argc)
            last_status = output_status;
        else if (f)
            call_function(f->body, argv, argc, last);
        else
        {
            last_status = b->fn(argc, argv);

            if (fflush(stdout) != 0 || ferror(stdout))
            {
                fprintf(stderr, "sh: %s: write error\n", argv[0]);
                clearerr(stdout);
                last_status = 1;
            }
        }

        restore_vars(&hidden);
    }

    if (n->redirs && !keep)
        restore_fds(&fds);
}

/* After a loop's body: whether the loop ends */
static int leaves_loop(void)
{
    if (leaving != L_BREAK && leaving != L_CONTINUE)
        return leaving != L_NONE;

    if (--leave_count > 0)
        return 1;

    int ends = leaving == L_BREAK;

    leaving = L_NONE;
    return ends;
}

static int run_condition(node_t *n)
{
    conditions++;
    run(n, 0);
    conditions--;
    return last_status == 0;
}

static void run_while(const node_t *n)
{
    int status = 0;

    loop_depth++;

    for (;;)
    {
        int yes = run_condition(n->a);

        if (leaving ? leaves_loop() : yes == (n->kind == N_UNTIL))
            break;

        /* "continue" in the condition */
        if (yes == (n->kind == N_UNTIL))
            continue;

        run(n->b, 0);
        status = last_status;

        if (leaves_loop())
            break;
    }

    loop_depth--;

    if (leaving != L_RETURN && leaving != L_STOP)
        last_status = status;
}

static void run_for(const node_t *n)
{
    int count = param_count;
    char **items;

    if (n->all_params)
    {
        /* set in the loop may change $1... */
        items = arena_alloc(&work, ((size_t)count + 1) * sizeof(char *));

        for (int i = 0; i < count; i++)
            items[i] = arena_copy(&work, params[i], strlen(params[i]));
    }
    else
        items = expand_words(n->words, &count);

    if (expand_failed)
        return;

    if (count == 0)
        last_status = 0;

    loop_depth++;

    for (int i = 0; i < count; i++)
    {
        var_set(n->name, items[i]);
        run(n->b, 0);

        if (leaves_loop())
            break;
    }

    loop_depth--;
}

static void run_case(const node_t *n, int last)
{
    char *value = expand_string(n->words);

    for (node_t *item = n->a; item; item = item->next)
    {
        for (word_t *w = item->words; w && !expand_failed; w = w->next)
        {
            if (fnmatch(expand_text(w->parts, E_PATTERN), value, 0) != 0 || expand_failed)
                continue;

            if (item->b)
                run(item->b, last);
            else
                last_status = 0;

            return;
        }
    }

    last_status = 0;
}

/* A loop, an if, { } */
static void run_compound(node_t *n, int last)
{
    saved_fds_t fds;

    if (n->redirs && redirect(n->redirs, &fds) != 0)
        last_status = 1;
    else if (!expand_failed)
    {
        switch (n->kind)
        {
            case N_IF:
                if (run_condition(n->a))
                    run(n->b, last);
                else if (leaving)
                    ;
                else if (n->c)
                    run(n->c, last);
                else
                    last_status = 0;
                break;

            case N_WHILE:
            case N_UNTIL:
                run_while(n);
                break;

            case N_FOR:
                run_for(n);
                break;

            case N_CASE:
                run_case(n, last);
                break;

            default:
                run(n->a, last);
                break;
        }
    }

    if (n->redirs)
        restore_fds(&fds);
}

/*
 * Runs n and leaves its exit code in last_status. last: this process has
 * nothing to do after it, so a program can take its place.
 */
static void run(node_t *n, int last)
{
    if (got_sigint)
    {
        last_status = 130;
        leaving = L_STOP;
    }

    if (leaving)
        return;

    mark_t mark = arena_mark(&work);
    int fails = 0;              /* a failure here ends the shell with set -e */

    switch (n->kind)
    {
        case N_SIMPLE:
            run_simple(n, last);
            fails = 1;
            break;

        case N_PIPE:
            launch(n->a, 1, NULL, 0);
            fails = 1;
            break;

        case N_NOT:
            run_condition(n->a);
            last_status = !last_status;
            break;

        case N_AND:
        case N_OR:
            if (run_condition(n->a) == (n->kind == N_AND))
                run(n->b, last);
            break;

        case N_LIST:
            for (node_t *c = n->a; c && !leaving; c = c->next)
                run(c, last && !c->next);
            break;

        case N_BACKGROUND:
            if (n->a->kind == N_PIPE)
                launch(n->a->a, 1, NULL, 1);
            else
                launch(n->a, 0, NULL, 1);
            break;

        case N_SUBSHELL:
            if (last && !interactive)
            {
                loop_depth = 0;
                run_compound(n, 1);
                fflush(stdout);
                exit(last_status);
            }

            launch(n, 0, NULL, 0);
            fails = 1;
            break;

        case N_FUNCTION:
            define_function(n->name, n->a);
            last_status = 0;
            break;

        default:
            run_compound(n, last);
            break;
    }

    if (expand_failed)
    {
        expand_failed = 0;
        last_status = 2;
        leaving = L_STOP;
    }

    if (fails && last_status != 0 && opt_errexit && !conditions && !leaving)
    {
        fflush(stdout);
        exit(last_status);
    }

    arena_release(&work, mark);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

/*
 * Reads and runs the next command line of s, with all the lines that
 * belong to it. Returns 0 at the end. last: nothing follows s.
 */
static int run_next(source_t *s, int last)
{
    arena_t memory = { 0 };
    mark_t nothing = arena_mark(&memory);
    int defined = functions_defined;
    node_t *n;
    int r = parse_next(s, &memory, &n);

    if (r < 0)
    {
        last_status = parse_cancelled ? 130 : 2;
        leaving = L_STOP;
    }
    else if (n && !opt_noexec)
        run(n, last && !s->fill && s->pos >= s->len);

    /* The body of a function defined just now is in there. */
    if (functions_defined == defined)
        arena_release(&memory, nothing);

    return r != 0;
}

/* All of the text, by the running shell */
static void run_text(const char *text, size_t len, int line, int last)
{
    source_t s = { .buf = text, .len = len, .line = line };

    while (!leaving && run_next(&s, last))
        ;
}

/* The whole file with "\r\n" as "\n"; malloc'ed. NULL after a message */
static char *read_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY), n;
    size_t len = 0, room = 4096;
    char *text;

    if (fd < 0)
    {
        fprintf(stderr, "sh: %s: %s\n", path, strerror(errno));
        return NULL;
    }

    text = xrealloc(NULL, room);

    while ((n = (int)read(fd, text + len, room - len)) > 0)
    {
        len += (size_t)n;

        if (len == room)
            text = xrealloc(text, room *= 2);
    }

    if (n < 0)
    {
        fprintf(stderr, "sh: %s: %s\n", path, strerror(errno));
        free(text);
        close(fd);
        return NULL;
    }

    close(fd);
    *size = 0;

    for (size_t i = 0; i < len; i++)
    {
        if (text[i] != '\r' || i + 1 == len || text[i + 1] != '\n')
            text[(*size)++] = text[i];
    }

    return text;
}

static int builtin_eval(int argc, char **argv)
{
    size_t len = 0;

    for (int i = 1; i < argc; i++)
        len += strlen(argv[i]) + 1;

    char *text = arena_alloc(&work, len + 1);

    for (int i = 1; i < argc; i++)
    {
        strcat(text, argv[i]);
        strcat(text, i + 1 < argc ? " " : "");
    }

    last_status = 0;

    if (++call_depth > MAX_CALLS)
    {
        fprintf(stderr, "sh: eval nested too deeply\n");
        last_status = 2;
        leaving = L_STOP;
    }

    run_text(text, strlen(text), 0, 0);
    call_depth--;
    return last_status;
}

/* . file [args]: runs the file's commands in this shell. */
static int builtin_source(int argc, char **argv)
{
    char path[PATH_MAX];
    size_t len;

    if (argc < 2)
    {
        fprintf(stderr, "usage: . file [args]\n");
        return 2;
    }

    char *text = read_file(find_program(argv[1], path) ? path : argv[1], &len);

    if (!text)
        return 1;

    char **old_params = params, **old_own = own_params;
    int old_count = param_count;

    if (argc > 2)
    {
        params = argv + 2;
        param_count = argc - 2;
        own_params = NULL;
    }

    last_status = 0;

    if (++call_depth > MAX_CALLS)
    {
        fprintf(stderr, "sh: files nested too deeply\n");
        last_status = 2;
        leaving = L_STOP;
    }

    run_text(text, len, 1, 0);
    call_depth--;

    if (leaving == L_RETURN)
        leaving = L_NONE;

    if (argc > 2)
    {
        free(own_params);
        params = old_params;
        param_count = old_count;
        own_params = old_own;
    }

    free(text);
    return last_status;
}

/* command -v name...: what the name stands for ("command name" is in run_simple()) */
static int builtin_command(int argc, char **argv)
{
    int status = argc > 1 ? 0 : 2;

    for (int i = 2; i < argc; i++)
    {
        char path[PATH_MAX];

        if (*function_slot(argv[i]) || find_builtin(argv[i]))
            printf("%s\n", argv[i]);
        else if (find_program(argv[i], path))
            printf("%s\n", path);
        else
            status = 127;
    }

    return status;
}

/* Appends to the line that s holds. */
static void source_add(source_t *s, const char *text, size_t len)
{
    if (s->len + len > s->room)
        s->own = xrealloc(s->own, s->room = 2 * (s->len + len) + 128);

    memcpy(s->own + s->len, text, len);
    s->len += len;
    s->buf = s->own;
}

/* The next line of the console */
static int fill_from_editor(source_t *s)
{
    char line[LINE_MAX];

    prompt_more = !s->fresh;
    tcsetpgrp(0);               /* Ctrl+C and Ctrl+Z come as keys */

    int eof = read_line(line);

    getkey_done();              /* commands get the terminal as it was (lines, echo) */
    tcsetpgrp(shell_pid);

    if (line_cancelled && !s->fresh)
    {
        parse_cancelled = 1;
        return 0;
    }

    if (eof)
        return 0;

    s->pos = s->len = 0;
    source_add(s, line, strlen(line));
    source_add(s, "\n", 1);
    return 1;
}

/*
 * The next line of s->fd. Takes no more than that: the commands may read
 * the lines that follow. With prompting, asks for it first (sh -i, e.g. a
 * remote session through telnetd, whose input is a pipe).
 */
static int fill_from_file(source_t *s)
{
    struct stat st;
    int regular = fstat(s->fd, &st) == 0 && S_ISREG(st.st_mode);

    s->pos = s->len = 0;

    if (prompting)
    {
        prompt_more = !s->fresh;

        if (s->fresh)
            reap_jobs();

        print_prompt();
    }

    for (;;)
    {
        char buf[512];
        int n = (int)read(s->fd, buf, regular ? sizeof(buf) : 1);

        if (n < 0 && errno == EINTR)
            continue;

        if (n <= 0)
            break;

        char *end = memchr(buf, '\n', (size_t)n);
        size_t len = end ? (size_t)(end - buf) + 1 : (size_t)n;

        source_add(s, buf, len);

        if (end)
        {
            if (len < (size_t)n)
                lseek(s->fd, (long)len - n, SEEK_CUR);

            break;
        }
    }

    if (s->len >= 2 && s->own[s->len - 2] == '\r' && s->own[s->len - 1] == '\n')
        s->own[--s->len - 1] = '\n';

    return s->len > 0;
}

/* Forgets what is left of a line, and why its commands were not run. */
static void next_line(source_t *s)
{
    /* After the ^C the terminal has shown */
    if (got_sigint)
        putchar('\n');

    leaving = L_NONE;
    got_sigint = 0;
    s->pos = s->len = 0;
    s->ended = 0;
}

static int run_input(int fd)
{
    source_t s = { .fill = fill_from_file, .fd = fd, .line = prompting ? 0 : 1 };

    while (run_next(&s, 0) && (prompting || !leaving))
    {
        if (prompting && leaving)
            next_line(&s);
    }

    if (prompting)
        printf("\n");

    return last_status;
}

static int run_script(const char *path)
{
    size_t len;
    char *text = read_file(path, &len);

    if (!text)
        return 127;

    run_text(text, len, 1, 1);
    return last_status;
}

static int run_console(void)
{
    source_t s = { .fill = fill_from_editor };

    interactive = 1;
    opt_noexec = 0;

    /*
     * The shell leads its own group. While it runs commands it has the
     * console, so that Ctrl+C can end a loop.
     */
    setpgid(0, 0);

    struct sigaction action = { 0 };

    action.sa_handler = on_sigint;      /* without SA_RESTART: read and wait end too */
    sigaction(SIGINT, &action, NULL);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);

    printf("RoxyOS shell. Type 'help' for commands, 'exit' to leave.\n");

    /* getkey() opens the console when first called: keep it off the descriptors 3~9 of scripts. */
    int low[10], count = 0;

    while (count < 10 && (low[count] = open("/dev/null", O_RDONLY | O_CLOEXEC)) >= 0 && low[count] < 9)
        count++;

    for (int first = 1;; first = 0)
    {
        reap_jobs();

        s.fresh = 1;

        /* The first line is read before it is run. */
        if (first)
        {
            int more = fill_from_editor(&s);

            for (int i = 0; i <= count && i < 10; i++)
            {
                if (low[i] >= 0)
                    close(low[i]);
            }

            if (!more)
                break;
        }

        if (!run_next(&s, 0))
            break;

        next_line(&s);
    }

    tcsetpgrp(0);
    return last_status;
}

int main(int argc, char **argv)
{
    int i = 1;

    shell_pid = getpid();
    import_environment();

    /* The kernel starts the first shell with an empty environment. */
    if (!var_get("PATH"))
        var_set("PATH", DEFAULT_PATH);
    if (!var_get("HOME"))
        var_set("HOME", "/");
    if (!var_get("SHELL"))
        var_set("SHELL", "/bin/sh");

    var_make("PATH")->exported = var_make("HOME")->exported = var_make("SHELL")->exported = 1;

    while (i < argc && set_option(argv[i]))
        i++;

    if (i + 1 < argc && strcmp(argv[i], "-c") == 0)
    {
        i++;

        /* "--" ends the options: glibc's system() and popen() run sh -c -- command. */
        if (i + 1 < argc && strcmp(argv[i], "--") == 0)
            i++;

        const char *text = argv[i++];

        if (i < argc)
            shell_name = argv[i++];

        params = argv + i;
        param_count = argc - i;
        run_text(text, strlen(text), 0, 1);
        return last_status;
    }

    /* -i: prompt for lines on standard input even though it is not the console. */
    if (i < argc && strcmp(argv[i], "-i") == 0)
    {
        prompting = 1;
        return run_input(STDIN_FILENO);
    }

    if (i < argc && argv[i][0] == '-')
    {
        fprintf(stderr, "sh: %s: unknown option\n", argv[i]);
        return 2;
    }

    if (i < argc)
    {
        shell_name = argv[i];
        params = argv + i + 1;
        param_count = argc - i - 1;
        return run_script(argv[i]);
    }

    /* Commands from a pipe or file: no prompt, no job control (the console is not ours). */
    if (!isatty(STDIN_FILENO))
        return run_input(STDIN_FILENO);

    return run_console();
}
