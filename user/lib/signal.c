#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

/* Signal names and descriptions (Linux numbering, abi.h). */

static const char *const names[NSIG] =
{
    0, "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL",
    "USR1", "SEGV", "USR2", "PIPE", "ALRM", "TERM", "STKFLT", "CHLD", "CONT",
    "STOP", "TSTP", "TTIN", "TTOU", "URG", "XCPU", "XFSZ", "VTALRM", "PROF",
    "WINCH", "IO", "PWR", "SYS",
};

static const char *const descriptions[NSIG] =
{
    0, "Hangup", "Interrupt", "Quit", "Illegal instruction", "Trace/breakpoint trap",
    "Aborted", "Bus error", "Floating point exception", "Killed",
    "User defined signal 1", "Segmentation fault", "User defined signal 2",
    "Broken pipe", "Alarm clock", "Terminated", "Stack fault", "Child exited",
    "Continued", "Stopped (signal)", "Stopped", "Stopped (tty input)",
    "Stopped (tty output)", "Urgent I/O condition", "CPU time limit exceeded",
    "File size limit exceeded", "Virtual timer expired", "Profiling timer expired",
    "Window changed", "I/O possible", "Power failure", "Bad system call",
};

int raise(int sig)
{
    return kill(getpid(), sig);
}

char *strsignal(int sig)
{
    if (sig <= 0 || sig >= NSIG)
        return (char *)"Unknown signal";

    return (char *)descriptions[sig];
}

const char *signal_name(int sig)
{
    return sig > 0 && sig < NSIG ? names[sig] : 0;
}

int signal_number(const char *name)
{
    if (isdigit((unsigned char)name[0]))
    {
        char *end;
        long n = strtol(name, &end, 10);

        return *end == '\0' && n >= 0 && n < NSIG ? (int)n : -1;
    }

    if (strncasecmp(name, "SIG", 3) == 0)
        name += 3;

    for (int i = 1; i < NSIG; i++)
    {
        if (strcasecmp(name, names[i]) == 0)
            return i;
    }

    return -1;
}
