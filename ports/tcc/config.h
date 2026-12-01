/*
 * TinyCC configuration for RoxyOS (normally written by tcc's ./configure).
 *
 * tcc is cross-built on the host with our libc (see the Makefile) and runs
 * inside RoxyOS, where it compiles, assembles and links i386 ELF programs
 * in one step. ports/tcc/roxyos.patch holds the source changes, all under
 * TCC_ROXYOS.
 *
 * Files inside RoxyOS:
 *   /bin/tcc
 *   /usr/include                libc headers
 *   /usr/lib                    libc.a, crt0.o
 *   /usr/lib/tcc                libtcc1.a (alloca)        = CONFIG_TCCDIR, {B}
 *   /usr/lib/tcc/include        tcc's stddef.h, stdarg.h, float.h, ...
 */

#define TCC_VERSION "0.9.27"

#define TCC_ROXYOS 1
#define TCC_TARGET_I386 1
#define CONFIG_TCC_STATIC 1             /* no dlopen */

#define CONFIG_TCCDIR "/usr/lib/tcc"
#define CONFIG_TCC_SYSINCLUDEPATHS "{B}/include:/usr/include"
#define CONFIG_TCC_LIBPATHS "/usr/lib"
#define CONFIG_TCC_CRTPREFIX "/usr/lib"
#define CONFIG_TCC_ELFINTERP "-"        /* never used: always static */
