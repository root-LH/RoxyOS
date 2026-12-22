# The C library, built inside RoxyOS by tcc (/usr/src/libc/Makefile).
# Same sources as the host build (user/lib, user/crt0.S).
#
#   make            libc.a and crt0.o
#   make install    copies them to /usr/lib or /usr/lib64 (what tcc links with)
#   make clean

include ../arch.mk

CC     = $(BIN)/tcc
AR     = $(BIN)/tcc -ar
CFLAGS = -Wall
O      = obj-$(ARCH)

SRCS := $(wildcard *.c)
ASMS := $(filter-out crt0.S,$(wildcard *.S))
OBJS  = $(SRCS:%.c=$(O)/%.o) $(ASMS:%.S=$(O)/%.o)

.PHONY: all install clean

all: $(O)/libc.a $(O)/crt0.o

$(O)/libc.a: $(OBJS)
	$(RM) $@
	$(AR) rcs $@ $(OBJS)

$(O)/%.o: %.c internal.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -c -o $@ $<

$(O)/%.o: %.S
	@mkdir -p $(O)
	$(CC) -c -o $@ $<

install: all
	cp $(O)/libc.a $(LIB)/libc.a
	cp $(O)/crt0.o $(LIB)/crt0.o

clean:
	$(RM) $(OBJS) $(O)/crt0.o $(O)/libc.a
