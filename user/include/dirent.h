#ifndef _DIRENT_H
#define _DIRENT_H

#include "abi.h"    /* DT_*, NAME_MAX */

/*
 * One directory entry. Laid out like the records getdents64 fills in
 * (struct linux_dirent64), so readdir hands out pointers into its buffer.
 */
struct dirent
{
    unsigned long long d_ino;
    long long d_off;
    unsigned short d_reclen;
    unsigned char d_type;           /* DT_REG, DT_DIR, DT_CHR, ... */
    char d_name[256];
};

/* A directory open for reading (user/lib/dirent.c). */
typedef struct DIR
{
    int fd;
    int pos;                        /* next record in buf */
    int len;                        /* bytes of buf filled */
    char buf[2048];
} DIR;

DIR *opendir(const char *path);

/* Next entry ("." and ".." included), or NULL at the end. Valid until the next readdir. */
struct dirent *readdir(DIR *dir);

int closedir(DIR *dir);

/* The system call: fills buf with records, returns the bytes used, 0 at the end, -1 on error. */
int getdents64(int fd, void *buf, unsigned int size);

#endif
