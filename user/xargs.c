#include <ctype.h>
#include <limits.h>
#include "batch.h"

/*
 * xargs [-0] [-d char] [-n count] [-L lines] [-s bytes] [-I mark] [-r] [-t] [command [args...]]
 * Runs command (default echo) with the words of standard input as further
 * arguments, as many at a time as fit.
 *   words   separated by blanks and newlines; '..' ".." and \c quote
 *   -0, -d  separated by NUL or char instead, nothing is special
 *   -n, -L, -s  at most so many words, input lines (one that ends in a blank
 *           goes on in the next), bytes a time
 *   -I      once for each line, which replaces mark in the arguments
 *   -r      do not run it at all without input
 *   -t      show each command on standard error
 * Exit code: 123 a command failed, 124 one exited with 255 (xargs stops),
 * 125 one was killed, 126 cannot be run, 127 not found.
 */
static int separator = -1;          /* -0 or -d; else words and quotes */
static int trace, status;

static char *word;
static size_t word_len, word_room;

static void word_add(int c)
{
    if (word_len + 1 >= word_room)
    {
        word_room = word_room ? word_room * 2 : 128;
        word = xrealloc(word, word_room);
    }

    word[word_len++] = (char)c;
    word[word_len] = '\0';
}

/*
 * Reads the next item into word; whole_line: blanks inside do not end it
 * (-I). Returns 0 at the end of the input. *line_ended: a newline followed.
 */
static int next_word(int whole_line, int *line_ended)
{
    int c, quote = 0, any = 0;

    word_len = 0;
    word_add('\0');
    word_len = 0;
    *line_ended = 0;

    if (separator >= 0)
    {
        while ((c = getchar()) != EOF && c != separator)
        {
            word_add(c);
            any = 1;
        }

        *line_ended = 1;
        return any || c != EOF;
    }

    while ((c = getchar()) != EOF)
    {
        if (quote)
        {
            if (c == '\n')
                break;

            if (c == quote)
                quote = 0;
            else
                word_add(c);

            continue;
        }

        if (c == '\n' || (isspace(c) && !whole_line))
        {
            if (!any)
                continue;

            /* A blank before the newline continues the line (POSIX): then this is not the end. */
            *line_ended = c == '\n';
            return 1;
        }

        if (isspace(c) && !any)
            continue;

        any = 1;

        if (c == '\'' || c == '"')
        {
            quote = c;
        }
        else if (c == '\\')
        {
            if ((c = getchar()) != EOF)
                word_add(c);
        }
        else
        {
            word_add(c);
        }
    }

    if (quote)
    {
        fflush(stdout);
        fprintf(stderr, "xargs: %s quote is not closed\n", quote == '"' ? "double" : "single");
        exit(1);
    }

    *line_ended = 1;
    return any;
}

static void run(const args_t *a)
{
    if (trace)
    {
        for (int i = 0; i < a->count; i++)
            fprintf(stderr, "%s%s", i ? " " : "", a->argv[i]);

        fputc('\n', stderr);
    }

    int st = args_run(a, 1);

    if (WIFSIGNALED(st))
    {
        fprintf(stderr, "xargs: %s: killed by signal %d\n", a->argv[0], WTERMSIG(st));
        exit(125);
    }

    int code = WEXITSTATUS(st);

    if (code == 126 || code == 127)
        exit(code);

    if (code == 255)
    {
        fprintf(stderr, "xargs: %s: exited with 255, stopping\n", a->argv[0]);
        exit(124);
    }

    if (code)
        status = 123;
}

int main(int argc, char **argv)
{
    long max_words = LONG_MAX, max_lines = LONG_MAX, max_bytes = LONG_MAX;
    const char *mark = NULL;
    int need_input = 0, ended, c;

    prog = "xargs";

    while ((c = getopt(argc, argv, "0d:n:L:s:I:rt")) != -1)
    {
        switch (c)
        {
            case '0': separator = '\0'; break;
            case 'd':
                if (strcmp(optarg, "\\n") == 0)
                    separator = '\n';
                else if (strcmp(optarg, "\\t") == 0)
                    separator = '\t';
                else if (strcmp(optarg, "\\0") == 0)
                    separator = '\0';
                else if (strlen(optarg) == 1)
                    separator = (unsigned char)*optarg;
                else
                    goto usage;
                break;
            case 'n': max_words = number_arg(optarg, LONG_MAX); break;
            case 'L': max_lines = number_arg(optarg, LONG_MAX); break;
            case 's': max_bytes = number_arg(optarg, LONG_MAX); break;
            case 'I': mark = optarg; break;
            case 'r': need_input = 1; break;
            case 't': trace = 1; break;
            default:  goto usage;
        }
    }

    if (max_words < 1 || max_lines < 1 || max_bytes < 1 || (mark && !*mark))
        goto usage;

    args_t a = { 0, 0, 0, 0 };

    if (mark)
    {
        if (optind >= argc)
            goto usage;

        while (next_word(1, &ended))
        {
            args_cut(&a, 0);

            for (int i = optind; i < argc; i++)
            {
                char *s = replace_all(argv[i], mark, word);

                args_add(&a, s);
                free(s);
            }

            run(&a);
        }

        return status;
    }

    if (optind >= argc)
        args_add(&a, "echo");

    for (int i = optind; i < argc; i++)
        args_add(&a, argv[i]);

    int fixed = a.count, ran = 0;
    long words = 0, lines = 0;

    while (next_word(0, &ended))
    {
        int fits = args_fit(&a, word_len) && a.bytes + word_len + 1 <= (size_t)max_bytes;

        if (!fits && words > 0)
        {
            run(&a);
            args_cut(&a, fixed);
            ran = 1;
            words = lines = 0;
            fits = args_fit(&a, word_len) && a.bytes + word_len + 1 <= (size_t)max_bytes;
        }

        if (!fits)
        {
            fprintf(stderr, "xargs: argument too long\n");
            return 1;
        }

        args_add(&a, word);
        words++;
        lines += ended;

        if (words == max_words || lines == max_lines)
        {
            run(&a);
            args_cut(&a, fixed);
            ran = 1;
            words = lines = 0;
        }
    }

    if (words > 0 || (!ran && !need_input))
        run(&a);

    return status;

usage:
    fprintf(stderr, "Usage: xargs [-0] [-d char] [-n count] [-L lines] [-s bytes] [-I mark] [-r] [-t]\n"
                    "             [command [args...]]\n");
    return 1;
}
