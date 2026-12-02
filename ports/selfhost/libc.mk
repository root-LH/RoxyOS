# The C library, built inside RoxyOS by tcc (/usr/src/libc/Makefile).
# Same sources as the host build (user/lib, user/crt0.S).
#
#   make            libc.a and crt0.o
#   make install    copies them to /usr/lib (what tcc links with)
#   make clean

CC     = tcc
AR     = tcc -ar
CFLAGS = -Wall

SRCS := $(wildcard *.c)
ASMS := $(filter-out crt0.S,$(wildcard *.S))
OBJS  = $(SRCS:.c=.o) $(ASMS:.S=.o)

.PHONY: all install clean

all: libc.a crt0.o

libc.a: $(OBJS)
	$(RM) $@
	$(AR) rcs $@ $(OBJS)

%.o: %.c internal.h
	$(CC) $(CFLAGS) -c -o $@ $<

%.o: %.S
	$(CC) -c -o $@ $<

install: all
	cp libc.a /usr/lib/libc.a
	cp crt0.o /usr/lib/crt0.o

clean:
	$(RM) $(OBJS) crt0.o libc.a
