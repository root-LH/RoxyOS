#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <roxy.h>

/* ps: every process (kernel threads and user programs, with their arguments). */

/* The command line of pid, or the name if there is none (a kernel thread, a zombie) */
static const char *command_line(const struct procinfo *p, char *buf, int size)
{
    snprintf(buf, (size_t)size, "/proc/%u/cmdline", p->pid);

    int fd = p->user ? open(buf, O_RDONLY) : -1;
    int len = fd < 0 ? 0 : (int)read(fd, buf, (size_t)size - 1);

    if (fd >= 0)
        close(fd);

    if (len <= 0)
        return p->name;

    /* Each argument ends in '\0'. */
    for (int i = 0; i < len; i++)
    {
        if (buf[i] == '\0' || buf[i] == '\n')
            buf[i] = ' ';
    }

    while (len > 0 && buf[len - 1] == ' ')
        len--;

    buf[len] = '\0';
    return buf;
}

int main(void)
{
    struct procinfo p;
    int used = 0, slots = 0;
    int self = getpid();
    char line[200];

    printf("PID   PPID  PGID  TYPE    STATE    COMMAND\n");

    for (int slot = 0;; slot++)
    {
        int r = procinfo(slot, &p);

        if (r < 0)
            break;

        slots++;

        if (r == 0)
            continue;

        used++;

        printf("%-4u  %-4u  %-4u  %-6s  %-7s  %s%s\n", p.pid, p.ppid, p.pgid,
               p.user ? "user" : "kernel", p.state, command_line(&p, line, sizeof(line)),
               (int)p.pid == self ? " *" : "");
    }

    /* For people, not for the next command of a pipe */
    if (isatty(STDOUT_FILENO))
        printf("%d/%d slots in use\n", used, slots);

    return 0;
}
