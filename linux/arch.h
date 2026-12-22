/*
 * Where this build of the Linux test programs lives in the image: i386
 * ones (gcc -m32) in /linux, x86-64 ones (-m64) in /linux64. The sources
 * are the same.
 */
#ifndef ARCH_H
#define ARCH_H

/* The Makefile's glibc builds are in a directory of their own (-DLINUX_DIR). */
#ifdef LINUX_DIR
#define LIB_DIR     "/lib/x86_64-linux-gnu"
#define LDSO        "ld-linux-x86-64.so.2"
#define BUSYBOX     "/bin/busybox64"
#define MACHINE     "x86_64"
#elif defined(__x86_64__)
#define LINUX_DIR   "/linux64"
#define LIB_DIR     "/usr/lib64"
#define LDSO        "ld-musl-x86_64.so.1"
#define BUSYBOX     "/bin/busybox64"
#define MACHINE     "x86_64"
#else
#define LINUX_DIR   "/linux"
#define LIB_DIR     "/usr/lib"
#define LDSO        "ld-musl-i386.so.1"
#define BUSYBOX     "/bin/busybox"
#define MACHINE     "i686"
#endif

#endif
