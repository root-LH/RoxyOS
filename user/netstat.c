#include <stdio.h>
#include <string.h>
#include <roxy.h>

/*
 * netstat [-t] [-u] [-w] [-l] [-p]: sockets and TCP connections.
 * -t/-u/-w show only TCP/UDP/raw (any mix; none = all), -l only TCP
 * listeners, -p the process holding each socket. Addresses are numeric.
 */

static int usage(void)
{
    fprintf(stderr, "usage: netstat [-t] [-u] [-w] [-l] [-p]\n");
    return 2;
}

static void format_addr(char *buf, size_t size, const unsigned char *a, unsigned port)
{
    if (port)
        snprintf(buf, size, "%u.%u.%u.%u:%u", a[0], a[1], a[2], a[3], port);
    else
        snprintf(buf, size, "%u.%u.%u.%u:*", a[0], a[1], a[2], a[3]);
}

/* Name of process pid, "" if it is gone. */
static const char *process_name(unsigned pid)
{
    static struct procinfo p;

    for (int slot = 0;; slot++)
    {
        int r = procinfo(slot, &p);

        if (r < 0)
            return "";

        if (r == 1 && p.pid == pid)
            return p.name;
    }
}

int main(int argc, char **argv)
{
    int tcp = 0, udp = 0, raw = 0, listening = 0, show_pid = 0;

    for (int i = 1; i < argc; i++)
    {
        if (argv[i][0] != '-' || !argv[i][1])
            return usage();

        for (const char *f = argv[i] + 1; *f; f++)
        {
            switch (*f)
            {
                case 't': tcp = 1; break;
                case 'u': udp = 1; break;
                case 'w': raw = 1; break;
                case 'l': listening = 1; break;
                case 'p': show_pid = 1; break;
                default:  return usage();
            }
        }
    }

    if (!tcp && !udp && !raw)
        tcp = udp = raw = 1;

    printf("Proto Recv-Q Send-Q Local Address         Foreign Address       State      %s\n",
           show_pid ? " PID/Program" : "");

    struct sockinfo s;
    int shown = 0;

    for (int i = 0; sockinfo(i, &s) == 0; i++)
    {
        const char *proto;

        if (s.type == SOCK_STREAM)
        {
            if (!tcp || (listening && strcmp(s.state, "LISTEN") != 0))
                continue;

            proto = "tcp";
        }
        else if (s.type == SOCK_DGRAM)
        {
            if (!udp || listening)
                continue;

            proto = "udp";
        }
        else
        {
            if (!raw || listening)
                continue;

            proto = "raw";
        }

        char local[24], remote[24];

        format_addr(local, sizeof(local), s.local_addr, s.local_port);
        format_addr(remote, sizeof(remote), s.remote_addr, s.remote_port);

        if (s.type == SOCK_RAW)
        {
            /* Raw sockets have no ports: the protocol stands in for one (ICMP = 1). */
            snprintf(local, sizeof(local), "%u.%u.%u.%u:%u", s.local_addr[0], s.local_addr[1],
                     s.local_addr[2], s.local_addr[3], s.protocol);
        }

        printf("%-5s %6u %6u %-21s %-21s %-11s", proto, s.recv_queued, s.send_queued,
               local, remote, s.state);

        if (show_pid)
        {
            if (s.pid)
                printf(" %u/%s", s.pid, process_name(s.pid));
            else
                printf(" -");
        }

        printf("\n");
        shown++;
    }

    if (!shown)
        printf("(no sockets)\n");

    return 0;
}
