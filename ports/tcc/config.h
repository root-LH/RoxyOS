/*
 * TinyCC configuration for RoxyOS (normally written by tcc's ./configure).
 *
 * tcc is cross-built on the host with our libc (see the Makefile) and runs
 * inside RoxyOS, where it compiles, assembles and links ELF programs in
 * one step. ports/tcc/roxyos.patch holds the source changes, all under
 * TCC_ROXYOS.
 *
 * tcc makes programs of the kind it is itself: an i386 tcc i386 ones, an
 * x86-64 tcc x86-64 ones. The two have their own libraries, so both can be
 * in one file system.
 *
 * Files inside RoxyOS (lib is lib64 for x86-64):
 *   /bin/tcc                    (the i386 one on the x86-64 system: /bin32/tcc)
 *   /usr/include                libc headers, the same for both
 *   /usr/lib                    libc.a, crt0.o
 *   /usr/lib/tcc                libtcc1.a (alloca)        = CONFIG_TCCDIR, {B}
 *   /usr/lib/tcc/include        tcc's stddef.h, stdarg.h, float.h, ...
 */

#define TCC_VERSION "0.9.27"

#define TCC_ROXYOS 1
#define CONFIG_TCC_STATIC 1             /* no dlopen */

#ifdef __x86_64__
#define TCC_TARGET_X86_64 1
#define ROXY_LIBDIR "/usr/lib64"
#else
#define TCC_TARGET_I386 1
#define ROXY_LIBDIR "/usr/lib"
#endif

#define CONFIG_TCCDIR ROXY_LIBDIR "/tcc"
#define CONFIG_TCC_SYSINCLUDEPATHS "{B}/include:/usr/include"
#define CONFIG_TCC_LIBPATHS ROXY_LIBDIR
#define CONFIG_TCC_CRTPREFIX ROXY_LIBDIR
#define CONFIG_TCC_ELFINTERP "-"        /* never used: always static */
