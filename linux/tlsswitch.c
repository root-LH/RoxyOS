/*
 * TLS across context switches: each copy stores its pid in a __thread
 * variable and checks it after many yields and timer preemptions while
 * other copies run. Start several at once:
 *
 *   /linux/tlsswitch & /linux/tlsswitch & /linux/tlsswitch
 *
 * With an argument, it then execs that program (a RoxyOS one without TLS
 * works too: exec must drop the TLS segment and reset %gs).
 */
#include <stdio.h>
#include <unistd.h>
#include <sched.h>

static __thread volatile int mine;

int main(int argc, char **argv)
{
    int pid = getpid(), bad = 0;

    mine = pid;

    /* Long enough (a second or more under QEMU) for the copies to overlap. */
    for (int i = 0; i < 30000000; i++)
    {
        if (mine != pid)
            bad++;

        if (i % 100000 == 0)
            sched_yield();
    }

    printf("tlsswitch %d: %s\n", pid, bad ? "TLS CHANGED UNDER US" : "TLS kept across switches");

    if (argc > 1)
    {
        execv(argv[1], argv + 1);
        perror("execv");
        return 2;
    }

    return bad != 0;
}
