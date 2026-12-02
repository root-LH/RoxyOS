# TinyCC, built inside RoxyOS by tcc itself (/usr/src/tcc/Makefile).
# The sources are tcc-0.9.27 with ports/tcc/roxyos.patch applied, and
# ports/tcc/config.h. tcc.c includes the rest (ONE_SOURCE).
#
#   make            tcc and libtcc1.a
#   make install    /bin/tcc, /usr/lib/tcc/libtcc1.a and tcc's own headers
#   make check      builds tcc again with the new tcc and compares the two:
#                   a compiler that compiles itself to the same bytes
#   make clean

CC     = tcc
AR     = tcc -ar
CFLAGS = -DONE_SOURCE=1 -I.

SRCS = tcc.c tcc.h config.h libtcc.c libtcc.h tccpp.c tccgen.c tccelf.c \
       tccasm.c tccrun.c tcctools.c tcctok.h elf.h stab.h stab.def \
       i386-gen.c i386-link.c i386-asm.c i386-asm.h i386-tok.h

HEADERS = float.h stdarg.h stdbool.h stddef.h varargs.h

.PHONY: all install check clean

all: tcc libtcc1.a

tcc: $(SRCS)
	$(CC) $(CFLAGS) -o $@ tcc.c

# alloca only: the 64-bit and float conversion helpers are in libc
libtcc1.a: alloca86.o
	$(RM) $@
	$(AR) rcs $@ alloca86.o

alloca86.o: alloca86.S
	$(CC) -c -o $@ alloca86.S

install: all
	cp tcc /bin/tcc
	cp libtcc1.a /usr/lib/tcc/libtcc1.a
	cp include/float.h /usr/lib/tcc/include/float.h
	cp include/stdarg.h /usr/lib/tcc/include/stdarg.h
	cp include/stdbool.h /usr/lib/tcc/include/stdbool.h
	cp include/stddef.h /usr/lib/tcc/include/stddef.h
	cp include/varargs.h /usr/lib/tcc/include/varargs.h

check: tcc
	./tcc $(CFLAGS) -o tcc2 tcc.c
	cmp tcc tcc2
	@echo tcc rebuilt itself: identical

clean:
	$(RM) tcc tcc2 alloca86.o libtcc1.a
