# Rebuilds the C library and the C compiler inside RoxyOS (/usr/src/Makefile).
#
#   cd /usr/src
#   make            libc, then tcc with that libc, both installed
#   make check      also: the new tcc compiles itself to the same binary
#   make clean
#
# On the x86-64 system, make ARCH=i386 [check] does the same for the 32-bit
# library and compiler (/bin32/tcc, /usr/lib). The objects of the two are
# kept apart, in obj-<arch>/.
#
# The order matters: tcc links with /usr/lib/libc.a, so libc goes first.

include arch.mk

.PHONY: all check clean

all:
	make -C libc ARCH=$(ARCH) install
	make -C tcc ARCH=$(ARCH) install

check: all
	make -C tcc ARCH=$(ARCH) check

clean:
	make -C libc ARCH=$(ARCH) clean
	make -C tcc ARCH=$(ARCH) clean
