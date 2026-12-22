# What /usr/src builds here (/usr/src/arch.mk): the x86-64 system, or with
# make ARCH=i386 the 32-bit one kept beside it in /bin32 and /usr/lib.

ARCH ?= x86_64

ifeq ($(ARCH),i386)
BIN = /bin32
LIB = /usr/lib
else
BIN = /bin
LIB = /usr/lib64
endif
