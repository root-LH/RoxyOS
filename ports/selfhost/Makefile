# Rebuilds the C library and the C compiler inside RoxyOS (/usr/src/Makefile).
#
#   cd /usr/src
#   make            libc, then tcc with that libc, both installed
#   make check      also: the new tcc compiles itself to the same binary
#   make clean
#
# The order matters: tcc links with /usr/lib/libc.a, so libc goes first.

.PHONY: all check clean

all:
	make -C libc install
	make -C tcc install

check: all
	make -C tcc check

clean:
	make -C libc clean
	make -C tcc clean
