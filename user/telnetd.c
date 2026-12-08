#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <roxy.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/*
 * telnetd [-p port]: remote shells over TCP (default port 23).
 *
 * Each connection gets a process of its own that starts "sh -i" with
 * pipes for its standard input and output, and relays between those and
 * the connection with poll(). Telnet (RFC 854) is handled just enough
 * for a client to work in its default line mode, echoing locally: option
 * requests are refused, CR LF and CR NUL become '\n', and '\n' goes out
 * as CR LF. A raw client such as nc works too.
 *
 * Ctrl+C (or telnet's Interrupt Process) ends what the shell is running;
 * the connection closing ends the shell. Programs that read keys
 * directly (edit, more) still read the console's keyboard, not the
 * connection.
 */

#define MAX_SESSIONS 4
#define PROC_MAX     32          /* more than the process table holds */

/* Telnet commands (RFC 854) */
#define IAC   255
#define DONT  254
#define DO    253
#define WONT  252
#define WILL  251
#define SB    250
#define BRK   243
#define IP    244
#define SE    240

enum { ST_DATA, ST_CR, ST_IAC, ST_OPT, ST_SB, ST_SB_IAC };

static int write_all(int fd, const void *buf, int len)
{
    const char *p = buf;

    while (len > 0)
    {
        int n = (int)write(fd, p, (size_t)len);

        if (n <= 0)
            return -1;

        p += n;
        len -= n;
    }

    return 0;
}

/* Kills every process started under the shell (not the shell itself, unless also_shell). */
static void kill_below(int shell, int also_shell)
{
    int group[PROC_MAX];
    int count = 1;

    group[0] = shell;

    /* Grow the set with every process whose parent is in it. */
    for (int changed = 1; changed;)
    {
        changed = 0;

        for (int slot = 0;; slot++)
        {
            struct procinfo pi;
            int r = procinfo(slot, &pi);

            if (r < 0)
                break;

            if (r == 0)
                continue;

            int in = 0, parent_in = 0;

            for (int i = 0; i < count; i++)
            {
                in |= group[i] == (int)pi.pid;
                parent_in |= group[i] == (int)pi.ppid;
            }

            if (!in && parent_in && count < PROC_MAX)
            {
                group[count++] = (int)pi.pid;
                changed = 1;
            }
        }
    }

    for (int i = count - 1; i >= (also_shell ? 0 : 1); i--)
        kill(group[i], SIGKILL);
}

/* Relays one connection to a shell. Runs in the session's own process. */
static int session(int sock, const char *peer)
{
    int in[2], out[2];

    if (pipe(in) < 0 || pipe(out) < 0)
    {
        write_all(sock, "telnetd: no pipes\r\n", 19);
        return 1;
    }

    int shell = fork();

    if (shell < 0)
    {
        write_all(sock, "telnetd: cannot start a shell (too many processes?)\r\n", 53);
        return 1;
    }

    if (shell == 0)
    {
        dup2(in[0], STDIN_FILENO);
        dup2(out[1], STDOUT_FILENO);
        dup2(out[1], STDERR_FILENO);
        close(in[0]);
        close(in[1]);
        close(out[0]);
        close(out[1]);
        close(sock);

        char *argv[] = { "sh", "-i", 0 };
        execv("/bin/sh", argv);
        _exit(127);
    }

    close(in[0]);
    close(out[1]);

    char banner[96];
    int n = snprintf(banner, sizeof(banner), "RoxyOS remote shell (you are %s). 'exit' ends it.\r\n",
                     peer);

    write_all(sock, banner, n);

    static unsigned char buf[2048], conv[4096];
    int state = ST_DATA, opt_cmd = 0;
    int input_open = 1;

    for (;;)
    {
        struct pollfd p[2] = {
            { sock, POLLIN, 0 },
            { out[0], POLLIN, 0 },
        };

        if (poll(p, 2, -1) < 0)
            break;

        /* The shell's output, LF as CR LF and 255 doubled. */
        if (p[1].revents)
        {
            n = (int)read(out[0], buf, sizeof(buf));

            if (n <= 0)
                break;                  /* the shell exited */

            int m = 0;

            for (int i = 0; i < n; i++)
            {
                if (buf[i] == '\n')
                    conv[m++] = '\r';
                else if (buf[i] == IAC)
                    conv[m++] = IAC;

                conv[m++] = buf[i];
            }

            if (write_all(sock, conv, m) < 0)
                break;
        }

        if (!p[0].revents)
            continue;

        n = (int)read(sock, buf, sizeof(buf));

        if (n <= 0)
            break;                      /* the client went away */

        int m = 0;
        unsigned char reply[3];

        for (int i = 0; i < n; i++)
        {
            unsigned char c = buf[i];

            switch (state)
            {
                case ST_CR:
                    state = ST_DATA;

                    if (c == '\n' || c == 0)
                        break;          /* CR LF, CR NUL: the '\n' is already out */
                    /* fall through */

                case ST_DATA:
                    if (c == IAC)
                        state = ST_IAC;
                    else if (c == '\r')
                    {
                        conv[m++] = '\n';
                        state = ST_CR;
                    }
                    else if (c == 3)
                        kill_below(shell, 0);   /* Ctrl+C */
                    else
                        conv[m++] = c;
                    break;

                case ST_IAC:
                    state = ST_DATA;

                    if (c == IAC)
                        conv[m++] = IAC;
                    else if (c == DO || c == DONT || c == WILL || c == WONT)
                    {
                        opt_cmd = c;
                        state = ST_OPT;
                    }
                    else if (c == SB)
                        state = ST_SB;
                    else if (c == IP || c == BRK)
                        kill_below(shell, 0);
                    break;

                case ST_OPT:
                    /* We do no options: refuse what is asked, never answer a refusal. */
                    if (opt_cmd == DO || opt_cmd == WILL)
                    {
                        reply[0] = IAC;
                        reply[1] = opt_cmd == DO ? WONT : DONT;
                        reply[2] = c;
                        write_all(sock, reply, 3);
                    }
                    state = ST_DATA;
                    break;

                case ST_SB:
                    if (c == IAC)
                        state = ST_SB_IAC;
                    break;

                case ST_SB_IAC:
                    state = c == SE ? ST_DATA : ST_SB;
                    break;
            }
        }

        if (m > 0 && input_open && write_all(in[1], conv, m) < 0)
        {
            close(in[1]);
            input_open = 0;
        }
    }

    /* Either side ended: the shell and what it runs go too. */
    if (input_open)
        close(in[1]);

    kill_below(shell, 1);
    waitpid(shell, 0, 0);
    close(out[0]);
    shutdown(sock, SHUT_WR);
    return 0;
}

int main(int argc, char **argv)
{
    int port = 23;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
            port = atoi(argv[++i]);
        else
            port = -1;
    }

    if (port <= 0 || port > 65535)
    {
        fprintf(stderr, "usage: telnetd [-p port]\n");
        return 2;
    }

    /* Close-on-exec: the shells do not keep the listener open. */
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);

    if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(lfd, 4) < 0)
    {
        fprintf(stderr, "telnetd: port %d: %s\n", port, strerror(errno));
        return 1;
    }

    fprintf(stderr, "telnetd: listening on port %d\n", port);

    int sessions = 0;

    for (;;)
    {
        /* Wake up now and then to collect finished sessions. */
        struct pollfd p = { lfd, POLLIN, 0 };
        int r = poll(&p, 1, 1000);
        int status;

        while (waitpid(-1, &status, WNOHANG) > 0)
            sessions--;

        if (r < 0)
        {
            if (errno == EINTR)
                break;
            continue;
        }

        if (r == 0)
            continue;

        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int fd = accept(lfd, (struct sockaddr *)&peer, &len);

        if (fd < 0)
            continue;

        char name[24];

        snprintf(name, sizeof(name), "%s:%u", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));

        if (sessions >= MAX_SESSIONS)
        {
            write_all(fd, "telnetd: too many sessions\r\n", 28);
            close(fd);
            continue;
        }

        fcntl(fd, F_SETFD, FD_CLOEXEC);

        int pid = fork();

        if (pid == 0)
        {
            close(lfd);
            int code = session(fd, name);
            close(fd);
            exit(code);
        }

        close(fd);

        if (pid < 0)
        {
            fprintf(stderr, "telnetd: cannot fork for %s\n", name);
            continue;
        }

        sessions++;
        fprintf(stderr, "telnetd: %s connected (session %d)\n", name, pid);
    }

    close(lfd);
    return 0;
}
