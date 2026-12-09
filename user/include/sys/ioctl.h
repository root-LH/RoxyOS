#ifndef _SYS_IOCTL_H
#define _SYS_IOCTL_H

/* ioctl(fd, request, arg): requests (TCGETS, TIOCGWINSZ, FIONBIO ...) in abi.h. */

#include "abi.h"

int ioctl(int fd, unsigned long request, ...);

#endif
