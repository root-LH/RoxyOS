# TinyCC, built inside RoxyOS by tcc itself (/usr/src/tcc/Makefile).
# The sources are tcc-0.9.27 with ports/tcc/roxyos.patch applied, and
# ports/tcc/config.h. tcc.c includes the rest (ONE_SOURCE).
#
#   make            tcc and libtcc1.a
#   make install    /bin/tcc, /usr/lib64/tcc/libtcc1.a and tcc's own headers
#                   (i386: /usr/lib; on the x86-64 system also /bin32/tcc)
#   make check      builds tcc again with the new tcc and compares the two:
#                   a compiler that compiles itself to the same bytes
#   make clean

include ../arch.mk

CC     = $(BIN)/tcc
AR     = $(BIN)/tcc -ar
CFLAGS = -DONE_SOURCE=1 -I.
O      = obj-$(ARCH)

ifeq ($(ARCH),i386)
ARCH_SRCS = i386-gen.c i386-link.c i386-asm.h
ALLOCA    = alloca86.S
else
ARCH_SRCS = x86_64-gen.c x86_64-link.c x86_64-asm.h
ALLOCA    = alloca86_64.S
endif

SRCS = tcc.c tcc.h config.h libtcc.c libtcc.h tccpp.c tccgen.c tccelf.c \
       tccasm.c tccrun.c tcctools.c tcctok.h elf.h stab.h stab.def \
       i386-asm.c i386-tok.h $(ARCH_SRCS)

.PHONY: all install check clean

all: $(O)/tcc $(O)/libtcc1.a

$(O)/tcc: $(SRCS)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ tcc.c

# alloca only: the conversion and variable argument helpers are in libc
$(O)/libtcc1.a: $(O)/alloca.o
	$(RM) $@
	$(AR) rcs $@ $(O)/alloca.o

$(O)/alloca.o: $(ALLOCA)
	@mkdir -p $(O)
	$(CC) -c -o $@ $(ALLOCA)

install: all
	cp $(O)/tcc $(BIN)/tcc
	cp $(O)/libtcc1.a $(LIB)/tcc/libtcc1.a
	cp include/float.h $(LIB)/tcc/include/float.h
	cp include/stdarg.h $(LIB)/tcc/include/stdarg.h
	cp include/stdbool.h $(LIB)/tcc/include/stdbool.h
	cp include/stddef.h $(LIB)/tcc/include/stddef.h
	cp include/varargs.h $(LIB)/tcc/include/varargs.h

check: $(O)/tcc
	$(O)/tcc $(CFLAGS) -o $(O)/tcc2 tcc.c
	cmp $(O)/tcc $(O)/tcc2
	@echo tcc rebuilt itself: identical

clean:
	$(RM) $(O)/tcc $(O)/tcc2 $(O)/alloca.o $(O)/libtcc1.a
