# 내장 규칙은 쓰지 않음: 끄면 규칙을 찾느라 파일을 뒤지는 시간이 줄어듦 (/mnt/d에서 약 2초)
MAKEFLAGS += -r

QEMU    = qemu-system-i386
GDB     = gdb

CC      = gcc
LD      = ld
ASM     = nasm
OBJCOPY = objcopy
AR      = ar

BUILD = build

# 디스크 이미지 크기. 섹터 2048부터 끝까지가 파일 시스템 (RXFS)
# 기존 이미지가 더 작으면 늘리고, fsadd.py가 파일을 보존한 채 RXFS를 새 크기로 다시 만듦
IMG_SIZE = 64M

# 커널/유저 공통. -MMD -MP: 헤더 의존성을 .d 파일로 생성
BASE_CFLAGS = -m32 $(COMMON_CFLAGS)
COMMON_CFLAGS = -ffreestanding \
              -fno-pie \
              -fno-stack-protector \
              -fno-builtin \
              -fno-asynchronous-unwind-tables \
              -fno-unwind-tables \
              -fno-exceptions \
              -nostdlib \
              -Wall -Wextra \
              -MMD -MP

# -g: kernel.elf에 디버그 정보 (디스크에는 --strip-all한 kernel-boot.elf가 들어가므로 크기 영향 없음)
# -mgeneral-regs-only: 커널은 FPU/SSE를 쓰지 않음 (유저 FPU 레지스터는 지연 전환, kernel/include/fpu.h)
# -D__KERNEL__: uapi/abi.h gives the x86-64 kernel the ia32 widths of the ABI structures
CFLAGS  = $(BASE_CFLAGS) -g -mgeneral-regs-only -D__KERNEL__
LDFLAGS = -m elf_i386 -T kernel/arch/x86/i386/linker.ld

# ---- Kernel ----
# 커널은 i386과 x86-64 두 가지로 빌드됨. kernel/arch/x86/에서 i386/과 x86_64/만 각자의 것이고
# 나머지 kernel/ 아래 .c/.asm은 공용. entry.asm은 _start가 맨 앞에 와야 하므로 따로 처리.
# 같은 이름의 .c/.asm(idt, tss)이 겹치지 않도록 오브젝트 이름에 확장자를 남김.
KERNEL_ARCH32 = kernel/arch/x86/i386
KERNEL_ARCH64 = kernel/arch/x86/x86_64
KERNEL_C     := $(sort $(shell find kernel -name '*.c' ! -path '$(KERNEL_ARCH64)/*'))
KERNEL_ASM   := $(sort $(shell find kernel -name '*.asm' ! -path '$(KERNEL_ARCH64)/*' ! -path $(KERNEL_ARCH32)/entry.asm))
KERNEL_ENTRY := $(BUILD)/$(KERNEL_ARCH32)/entry.asm.o
KERNEL_OBJS  := $(KERNEL_ENTRY) $(patsubst %,$(BUILD)/%.o,$(KERNEL_C) $(KERNEL_ASM))

# ---- x86-64 kernel (ROADMAP 단계 12) ----
# make run64로 qemu-system-x86_64에서 실행 (build/os64.img).
# i386 프로그램은 compat 모드로(64-2), x86-64 프로그램은 syscall 명령으로(64-3) 실행. 유저 공간도 64비트(64-4)
# -mcmodel=kernel: -2GB(0xFFFFFFFF80000000)에 링크. -mno-red-zone: 인터럽트가 스택 아래를 덮어쓰지 않도록
KERNEL64_BUILD = $(BUILD)/x86_64
KERNEL64_C    := $(sort $(shell find kernel -name '*.c' ! -path '$(KERNEL_ARCH32)/*'))
KERNEL64_ASM  := $(sort $(shell find kernel -name '*.asm' ! -path '$(KERNEL_ARCH32)/*' ! -path $(KERNEL_ARCH64)/entry.asm))
KERNEL64_ENTRY = $(KERNEL64_BUILD)/$(KERNEL_ARCH64)/entry.asm.o
KERNEL64_OBJS := $(KERNEL64_ENTRY) $(patsubst %,$(KERNEL64_BUILD)/%.o,$(KERNEL64_C) $(KERNEL64_ASM))
CFLAGS64       = -m64 $(COMMON_CFLAGS) -g -mgeneral-regs-only -mcmodel=kernel -mno-red-zone -D__KERNEL__
LDFLAGS64      = -m elf_x86_64 -z max-page-size=0x1000 -z noexecstack --no-warn-rwx-segments \
                 -T $(KERNEL_ARCH64)/linker.ld

# 디스크의 커널 자리 (boot/layout.inc의 KERNEL_LBA, KERNEL_MAX_SECTORS와 같게)
KERNEL_LBA       = 16
KERNEL_MAX_BYTES = $$(((2048 - $(KERNEL_LBA)) * 512))

# ---- User programs (installed into SimpleFS inside os.img) ----
# user/*.c 파일 하나가 프로그램 하나. user/lib/(*.c, *.S)는 libc.a로 묶어서 링크
# 어셈블리(crt0.S, lib/*.S)는 GNU as 문법 + C 전처리기: OS 안의 tcc도 같은 파일을 빌드 (/usr/src/libc)
USER_BUILD      = $(BUILD)/user
USER_PROGS     := $(basename $(notdir $(wildcard user/*.c)))
USER_ELFS       = $(addprefix $(USER_BUILD)/,$(addsuffix .elf,$(USER_PROGS)))
USER_LIBC_OBJS := $(patsubst user/lib/%.c,$(USER_BUILD)/lib/%.o,$(wildcard user/lib/*.c)) \
                  $(patsubst user/lib/%.S,$(USER_BUILD)/lib/%.o,$(wildcard user/lib/*.S))
USER_LIBC       = $(USER_BUILD)/libc.a
# -nostdinc: 호스트 glibc 헤더 대신 user/include만 사용 (stddef/stdarg/stdint는 gcc 내장 헤더)
# -fno-tree-loop-distribute-patterns: -O2가 memset/memcpy 루프를 자기 자신 호출로 바꾸지 않도록
GCC_INCLUDE    := $(shell $(CC) -print-file-name=include)
USER_COMMON_CFLAGS = $(COMMON_CFLAGS) -O2 -fno-tree-loop-distribute-patterns \
                  -nostdinc -isystem $(GCC_INCLUDE) -Iuser/include -Ikernel/include/uapi
USER_CFLAGS     = -m32 $(USER_COMMON_CFLAGS)
USER_LDFLAGS    = -m elf_i386 -T user/linker.ld -s

# x86-64판 (64-4): 같은 소스를 -m64로. os64.img에서는 이것이 /bin, 32비트판이 /bin32 (compat 시험용)
USER64_BUILD     = $(BUILD)/user64
USER64_ELFS      = $(USER_PROGS:%=$(USER64_BUILD)/%.elf)
USER64_LIBC_OBJS = $(USER_LIBC_OBJS:$(USER_BUILD)/%=$(USER64_BUILD)/%)
USER64_LIBC      = $(USER64_BUILD)/libc.a
USER64_CFLAGS    = -m64 $(USER_COMMON_CFLAGS)
USER64_LDFLAGS   = -m elf_x86_64 -z max-page-size=0x1000 -z noexecstack --no-warn-rwx-segments \
                   -T user/linker.ld -Ttext-segment=0x400000 -s

# gdb 포트. 이 PC에서는 기본값 1234가 열리지 않아서 26000을 씀 (make debug GDB_PORT=1234 처럼 변경 가능)
GDB_PORT ?= 26000

# -rtc base=localtime: CMOS 시계를 호스트의 현지 시간으로 (date, time())
# QEMU_FLAGS: 디스크 이미지 말고 run과 run64가 같이 쓰는 것
QEMU_FLAGS = -no-reboot \
             -rtc base=localtime \
             -serial stdio

# 네트워크: e1000 NIC + QEMU user 네트워크(SLIRP: 게스트 10.0.2.15, 게이트웨이 10.0.2.2, DNS 10.0.2.3)
# 오가는 프레임은 build/net.pcap에 기록 (Wireshark로 열기). NIC 없이 실행하려면 make run NET=0
# hostfwd: 호스트의 TCP 8080 → OS 안의 80 (예: OS에서 httpd, 호스트 브라우저에서 http://localhost:8080)
# tftp: SLIRP 내장 TFTP 서버(10.0.2.2)가 build/tftp를 보여줌 (OS에서 tftp get 파일이름)
# hostfwd: 호스트의 TCP 2323 → OS 안의 23 (OS에서 telnetd, 호스트에서 telnet localhost 2323)
# NIC=virtio: e1000 대신 virtio-net (레거시 PCI 1af4:1000, disable-modern=on)
# NIC2=e1000|virtio: 두 번째 NIC(eth1)를 별도 SLIRP 네트워크 10.0.3.0/24에 붙임, 프레임은 build/net1.pcap
NET ?= 1
NIC ?= e1000
NIC2 ?=
TFTP_DIR = $(BUILD)/tftp
comma := ,
nic_device = $(if $(filter virtio,$(1)),virtio-net-pci$(comma)disable-modern=on,$(1))
ifeq ($(NET),1)
QEMU_FLAGS += -netdev user,id=n0,hostfwd=tcp::8080-:80,hostfwd=tcp::2323-:23,tftp=$(TFTP_DIR) \
              -device $(call nic_device,$(NIC)),netdev=n0 \
              -object filter-dump,id=f0,netdev=n0,file=$(BUILD)/net.pcap
ifneq ($(NIC2),)
QEMU_FLAGS += -netdev user,id=n1,net=10.0.3.0/24 -device $(call nic_device,$(NIC2)),netdev=n1 \
              -object filter-dump,id=f1,netdev=n1,file=$(BUILD)/net1.pcap
endif
else
# 지정하지 않으면 QEMU가 기본 NIC(e1000)를 붙이므로 명시적으로 끔
QEMU_FLAGS += -nic none
endif

.PHONY: all compat user user64 tcc linux linux64 busybox run debug gdb run64 debug64 gdb64 clean distclean

# 기본 빌드는 우리 소스와 tcc만. Linux 호환 시험(musl, busybox, glibc)은 make compat이 같은 이미지에
# 더함 (ports/compat.mk): make compat && make run
all: $(BUILD)/os.img $(BUILD)/os64.img

# ---- Pattern rules ----

$(BUILD)/%.c.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.asm.o: %.asm
	@mkdir -p $(@D)
	$(ASM) -f elf32 -g -MD $(@:.o=.d) -MP $< -o $@

# x86-64 커널: 위 규칙보다 줄기(stem)가 짧아서 build/x86_64/ 아래에는 이쪽이 쓰임
$(KERNEL64_BUILD)/%.c.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS64) -c $< -o $@

$(KERNEL64_BUILD)/%.asm.o: %.asm
	@mkdir -p $(@D)
	$(ASM) -f elf64 -g -MD $(@:.o=.d) -MP $< -o $@

$(USER_BUILD)/%.o: user/%.c
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# -Ikernel/include/uapi: syscall.S가 sysnum.h(시스템 콜 번호)를 include
$(USER_BUILD)/crt0.o: user/crt0.S
	@mkdir -p $(@D)
	$(CC) -m32 -MMD -MP -Ikernel/include/uapi -c $< -o $@

$(USER_BUILD)/lib/%.o: user/lib/%.S
	@mkdir -p $(@D)
	$(CC) -m32 -MMD -MP -Ikernel/include/uapi -c $< -o $@

$(USER_LIBC): $(USER_LIBC_OBJS)
	@rm -f $@
	$(AR) rcs $@ $^

# crt0.o must come first so _start leads .text
$(USER_BUILD)/%.elf: $(USER_BUILD)/crt0.o $(USER_BUILD)/%.o $(USER_LIBC) user/linker.ld
	$(LD) $(USER_LDFLAGS) -o $@ $(USER_BUILD)/crt0.o $(USER_BUILD)/$*.o $(USER_LIBC)

$(USER64_BUILD)/%.o: user/%.c
	@mkdir -p $(@D)
	$(CC) $(USER64_CFLAGS) -c $< -o $@

$(USER64_BUILD)/crt0.o: user/crt0.S
	@mkdir -p $(@D)
	$(CC) -m64 -MMD -MP -Ikernel/include/uapi -c $< -o $@

$(USER64_BUILD)/lib/%.o: user/lib/%.S
	@mkdir -p $(@D)
	$(CC) -m64 -MMD -MP -Ikernel/include/uapi -c $< -o $@

$(USER64_LIBC): $(USER64_LIBC_OBJS)
	@rm -f $@
	$(AR) rcs $@ $^

$(USER64_BUILD)/%.elf: $(USER64_BUILD)/crt0.o $(USER64_BUILD)/%.o $(USER64_LIBC) user/linker.ld
	$(LD) $(USER64_LDFLAGS) -o $@ $(USER64_BUILD)/crt0.o $(USER64_BUILD)/$*.o $(USER64_LIBC)

.SECONDARY: $(USER_ELFS) $(USER_LIBC_OBJS) $(USER_BUILD)/crt0.o $(USER_PROGS:%=$(USER_BUILD)/%.o) \
            $(USER64_ELFS) $(USER64_LIBC_OBJS) $(USER64_BUILD)/crt0.o $(USER_PROGS:%=$(USER64_BUILD)/%.o)

user: $(USER_ELFS) user64

user64: $(USER64_ELFS)

# ---- 외부 소스 (tcc, 그리고 make compat의 musl, busybox) ----
# 받은 파일과 빌드 결과는 make clean이 남김 (지우는 것은 make distclean). musl과 busybox는 호스트의
# 임시 디렉터리에서 병렬로 빌드하고 결과만 build/로 가져옴: WSL에서 /mnt/d에 작은 파일 수천 개를
# 쓰는 것보다 5배 넘게 빠름. 하위 make는 이 make의 플래그(-n, -j)를 물려받지 않음
PORT_JOBS ?= $(shell nproc)
PORT_MAKE  = env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -j$(PORT_JOBS)
FETCH      = curl -fsSL --retry 3
# 임시 디렉터리 $$T (끝나면 지움)
PORT_TMP   = set -e; T=$$(mktemp -d); trap 'rm -rf -- "$${T:?}"' EXIT; trap 'exit 1' INT TERM

# ---- TinyCC (OS 안에서 쓰는 C 컴파일러, ROADMAP 6.5 D) ----
# 공식 릴리스를 받아서 ports/tcc/roxyos.patch를 적용하고, 우리 libc로 크로스 빌드 → /bin/tcc
# 설정은 ports/tcc/config.h (./configure 대신). 받은 파일은 build/tcc에 있음 (make distclean이면 다시 받음)
TCC_VERSION = 0.9.27
TCC_TARBALL = tcc-$(TCC_VERSION).tar.bz2
TCC_URL     = https://download.savannah.gnu.org/releases/tinycc/$(TCC_TARBALL)
TCC_SHA256  = de23af78fca90ce32dff2dd45b3432b2334740bb9bb7b05bf60fdbfc396ceb9c
TCC_BUILD   = $(BUILD)/tcc
TCC_SRC     = $(TCC_BUILD)/tcc-$(TCC_VERSION)
# -w: TCC 소스의 경고는 우리 코드가 아니므로 끔. -fno-strict-aliasing: TCC가 타입 퍼닝을 씀
TCC_CFLAGS  = -w -fno-strict-aliasing -Iports/tcc -I$(TCC_SRC) -DONE_SOURCE=1
# TCC 자체 헤더 (stddef.h, stdarg.h 등 컴파일러가 제공하는 것) → /usr/lib/tcc/include
TCC_HEADERS = float.h stdarg.h stdbool.h stddef.h varargs.h

# OS 안의 /usr/src/tcc에 넣는 소스 (아래 규칙의 대상이라 규칙보다 먼저 정의해야 함)
TCC_SELFHOST_SRCS = tcc.c tcc.h libtcc.c libtcc.h tccpp.c tccgen.c tccelf.c tccasm.c \
                    tccrun.c tcctools.c tcctok.h elf.h stab.h stab.def \
                    i386-gen.c i386-link.c i386-asm.c i386-asm.h i386-tok.h \
                    x86_64-gen.c x86_64-link.c x86_64-asm.h

$(TCC_BUILD)/$(TCC_TARBALL):
	@mkdir -p $(@D)
	$(FETCH) -o $@.part $(TCC_URL)
	echo "$(TCC_SHA256)  $@.part" | sha256sum -c --quiet
	mv $@.part $@

$(TCC_SRC)/.patched: $(TCC_BUILD)/$(TCC_TARBALL) ports/tcc/roxyos.patch
	rm -rf $(TCC_SRC)
	tar -xjf $< -C $(TCC_BUILD)
	patch -s -d $(TCC_SRC) -p1 < ports/tcc/roxyos.patch
	touch $@

# touch: 압축에서 나온 옛 시각 그대로면 매번 다시 만들 것으로 보임
$(TCC_SRC)/include/%.h: $(TCC_SRC)/.patched
	@touch $@
$(TCC_SELFHOST_SRCS:%=$(TCC_SRC)/%) $(TCC_SRC)/lib/alloca86.S $(TCC_SRC)/lib/alloca86_64.S: $(TCC_SRC)/.patched
	@touch $@

$(TCC_BUILD)/tcc.o: $(TCC_SRC)/.patched ports/tcc/config.h
	$(CC) $(USER_CFLAGS) $(TCC_CFLAGS) -c $(TCC_SRC)/tcc.c -o $@

$(USER_BUILD)/tcc.elf: $(USER_BUILD)/crt0.o $(TCC_BUILD)/tcc.o $(USER_LIBC) user/linker.ld
	$(LD) $(USER_LDFLAGS) -o $@ $(USER_BUILD)/crt0.o $(TCC_BUILD)/tcc.o $(USER_LIBC)

# libtcc1.a: alloca만. 64비트 정수/실수 변환 런타임은 libc에 있음 (gcc 프로그램과 같이 씀)
$(TCC_BUILD)/libtcc1.a: $(TCC_SRC)/.patched
	$(CC) -m32 -c $(TCC_SRC)/lib/alloca86.S -o $(TCC_BUILD)/alloca86.o
	@rm -f $@
	$(AR) rcs $@ $(TCC_BUILD)/alloca86.o

# x86-64 프로그램을 만드는 x86-64 tcc (64-4). 대상은 config.h가 컴파일러의 아키텍처를 따라 고름
$(TCC_BUILD)/tcc64.o: $(TCC_SRC)/.patched ports/tcc/config.h
	$(CC) $(USER64_CFLAGS) $(TCC_CFLAGS) -c $(TCC_SRC)/tcc.c -o $@

$(USER64_BUILD)/tcc.elf: $(USER64_BUILD)/crt0.o $(TCC_BUILD)/tcc64.o $(USER64_LIBC) user/linker.ld
	$(LD) $(USER64_LDFLAGS) -o $@ $(USER64_BUILD)/crt0.o $(TCC_BUILD)/tcc64.o $(USER64_LIBC)

$(TCC_BUILD)/lib64/libtcc1.a: $(TCC_SRC)/.patched
	@mkdir -p $(@D)
	$(CC) -m64 -c $(TCC_SRC)/lib/alloca86_64.S -o $(@D)/alloca86_64.o
	@rm -f $@
	$(AR) rcs $@ $(@D)/alloca86_64.o

tcc: $(USER_BUILD)/tcc.elf $(TCC_BUILD)/libtcc1.a $(USER64_BUILD)/tcc.elf $(TCC_BUILD)/lib64/libtcc1.a

# ---- Kernel image ----

$(BUILD)/kernel.elf: $(KERNEL_OBJS) $(KERNEL_ARCH32)/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJS)

$(KERNEL64_BUILD)/kernel.elf: $(KERNEL64_OBJS) $(KERNEL_ARCH64)/linker.ld
	$(LD) $(LDFLAGS64) -o $@ $(KERNEL64_OBJS)

# 디스크에 들어가는 커널: 디버그 정보와 심볼을 뺀 ELF (Stage2가 PT_LOAD 세그먼트를 올림)
%/kernel-boot.elf: %/kernel.elf
	$(OBJCOPY) --strip-all $< $@
	@test $$(stat -c%s $@) -le $(KERNEL_MAX_BYTES) || \
	    { echo "$@ is larger than the kernel area on disk ($(KERNEL_MAX_BYTES) bytes)"; rm -f $@; false; }

# ---- Bootloader ----

$(BUILD)/stage1.bin: boot/stage1.asm boot/layout.inc
	@mkdir -p $(@D)
	$(ASM) -f bin $< -o $@

$(BUILD)/stage2.bin: boot/stage2.asm boot/layout.inc boot/gdt.inc
	@mkdir -p $(@D)
	$(ASM) -f bin $< -o $@

# ---- Disk image ----

# 개발용 파일 (OS 안의 컴파일러가 씀): libc 헤더 → /usr/include, libc.a와 crt0.o → /usr/lib
# 유저 헤더가 "abi.h"를, syscall.S가 "sysnum.h"를 include하므로 uapi 헤더도 같이 넣음
DEV_HEADERS := $(wildcard user/include/*.h user/include/sys/*.h user/include/netinet/*.h \
                          user/include/arpa/*.h kernel/include/uapi/*.h)
DEV_LIBS     = $(USER_LIBC) $(USER_BUILD)/crt0.o

# fsadd.py에 넘길 "<OS 안 경로> <호스트 파일>" 목록
# TCC: /bin/tcc, /usr/lib/tcc/libtcc1.a, /usr/lib/tcc/include/*.h (config.h의 CONFIG_TCCDIR)
TCC_FILES = $(USER_BUILD)/tcc.elf $(TCC_BUILD)/libtcc1.a $(TCC_HEADERS:%=$(TCC_SRC)/include/%)

# 셀프 호스팅용 소스 (ROADMAP 6.5 F): OS 안에서 `cd /usr/src; make`로 libc와 tcc를 다시 빌드
# /usr/src/Makefile, /usr/src/libc (user/lib + crt0.S), /usr/src/tcc (패치된 tcc 소스 + config.h)
# 각 디렉터리의 Makefile은 ports/selfhost/*.mk
LIBC_SRC_FILES    = $(wildcard user/lib/*.c user/lib/*.S user/lib/*.h) user/crt0.S
SRC_FILES = /usr/src/Makefile ports/selfhost/Makefile /usr/src/arch.mk ports/selfhost/arch-i386.mk \
            /usr/src/libc/Makefile ports/selfhost/libc.mk \
            $(foreach f,$(LIBC_SRC_FILES),/usr/src/libc/$(notdir $(f)) $(f)) \
            /usr/src/tcc/Makefile ports/selfhost/tcc.mk \
            /usr/src/tcc/config.h ports/tcc/config.h \
            /usr/src/tcc/alloca86.S $(TCC_SRC)/lib/alloca86.S \
            /usr/src/tcc/alloca86_64.S $(TCC_SRC)/lib/alloca86_64.S \
            $(foreach f,$(TCC_SELFHOST_SRCS),/usr/src/tcc/$(f) $(TCC_SRC)/$(f)) \
            $(foreach h,$(TCC_HEADERS),/usr/src/tcc/include/$(h) $(TCC_SRC)/include/$(h))
SRC_DEPS  = $(filter-out /%,$(SRC_FILES))

# 설정 파일: etc/hosts → /etc/hosts. /etc/resolv.conf는 커널 DHCP 클라이언트가 씀
ETC_FILES := $(wildcard etc/*)

IMG_FILES = $(foreach p,$(USER_PROGS),/bin/$(p) $(USER_BUILD)/$(p).elf) \
            $(foreach f,$(ETC_FILES),/$(f) $(f)) \
            $(foreach h,$(DEV_HEADERS),/usr/include/$(patsubst user/include/%,%,$(patsubst kernel/include/uapi/%,%,$(h))) $(h)) \
            $(foreach l,$(DEV_LIBS),/usr/lib/$(notdir $(l)) $(l)) \
            /bin/tcc $(USER_BUILD)/tcc.elf \
            /usr/lib/tcc/libtcc1.a $(TCC_BUILD)/libtcc1.a \
            $(foreach h,$(TCC_HEADERS),/usr/lib/tcc/include/$(h) $(TCC_SRC)/include/$(h)) \
            $(SRC_FILES)

$(BUILD)/os.img: $(BUILD)/stage1.bin $(BUILD)/stage2.bin $(BUILD)/kernel-boot.elf \
                 $(USER_ELFS) $(DEV_HEADERS) $(DEV_LIBS) $(TCC_FILES) $(SRC_DEPS) $(ETC_FILES) \
                 tools/fsadd.py
	@# 기존 이미지는 파일 시스템을 보존하고, 작으면 IMG_SIZE까지만 늘림 (truncate '>' = 최소 크기)
	truncate -s '>$(IMG_SIZE)' $@
	dd if=$(BUILD)/stage1.bin of=$@ conv=notrunc
	dd if=$(BUILD)/stage2.bin of=$@ bs=512 seek=1 conv=notrunc
	dd if=$(BUILD)/kernel-boot.elf of=$@ bs=512 seek=$(KERNEL_LBA) conv=notrunc
	python3 tools/fsadd.py $@ $(IMG_FILES)

# x86-64 시스템: os.img의 파일 시스템에서 커널과 유저 공간을 64비트로 바꾼 것 (64-4).
#   /bin        x86-64 프로그램과 tcc (/bin/i386-tcc: `tcc -m32`가 부르는 것)
#   /bin32      i386 프로그램과 tcc (compat 모드 시험용)
#   /usr/lib64  x86-64 libc.a·crt0.o·tcc/ (i386 것은 os.img처럼 /usr/lib)
#   /usr/src    둘 다 빌드: make, make ARCH=i386
USER64_FILES = $(foreach p,$(USER_PROGS) tcc,/bin/$(p) $(USER64_BUILD)/$(p).elf /bin32/$(p) $(USER_BUILD)/$(p).elf) \
               /bin/i386-tcc $(USER_BUILD)/tcc.elf \
               /usr/lib64/libc.a $(USER64_LIBC) /usr/lib64/crt0.o $(USER64_BUILD)/crt0.o \
               /usr/lib64/tcc/libtcc1.a $(TCC_BUILD)/lib64/libtcc1.a \
               $(foreach h,$(TCC_HEADERS),/usr/lib64/tcc/include/$(h) $(TCC_SRC)/include/$(h)) \
               /usr/src/arch.mk ports/selfhost/arch-x86_64.mk

$(BUILD)/os64.img: $(BUILD)/os.img $(KERNEL64_BUILD)/kernel-boot.elf $(filter-out /%,$(USER64_FILES))
	cp $(BUILD)/os.img $@
	dd if=$(KERNEL64_BUILD)/kernel-boot.elf of=$@ bs=512 seek=$(KERNEL_LBA) conv=notrunc
	python3 tools/fsadd.py $@ $(USER64_FILES)

# ---- 남이 만든 Linux 프로그램 (make compat) ----
include ports/compat.mk

# ---- Run / debug ----

# QEMU 디버그 로그(build/qemu.log). 기본은 cpu_reset만: 트리플 폴트로 리셋될 때만 기록돼 비용 없음.
# 인터럽트까지 보려면 make run QEMU_LOG=int,cpu_reset — 인터럽트(타이머 1000Hz, 시스템 콜)마다
# 레지스터를 기록하므로 매우 느림 (WSL에서 /mnt/d에 쓰면 75배쯤)
QEMU_LOG ?= cpu_reset

run: all
	@mkdir -p $(TFTP_DIR)
	$(QEMU) -drive format=raw,file=$(BUILD)/os.img $(QEMU_FLAGS) \
	-d $(QEMU_LOG) \
	-D $(BUILD)/qemu.log

# QEMU가 첫 명령에서 멈추고 :$(GDB_PORT)에서 gdb를 기다림. 다른 터미널에서 `make gdb`
debug: all
	@mkdir -p $(TFTP_DIR)
	$(QEMU) -drive format=raw,file=$(BUILD)/os.img $(QEMU_FLAGS) -gdb tcp::$(GDB_PORT) -S

gdb:
	$(GDB) $(BUILD)/kernel.elf \
	-ex "target remote :$(GDB_PORT)" \
	-ex "break kernel_main" \
	-ex "continue"

# x86-64 커널. 트리플 폴트는 build/qemu64.log
QEMU64 = qemu-system-x86_64
QEMU64_FLAGS = -drive format=raw,file=$(BUILD)/os64.img $(QEMU_FLAGS)

run64: $(BUILD)/os64.img
	@mkdir -p $(TFTP_DIR)
	$(QEMU64) $(QEMU64_FLAGS) -d $(QEMU_LOG) -D $(BUILD)/qemu64.log

debug64: $(BUILD)/os64.img
	@mkdir -p $(TFTP_DIR)
	$(QEMU64) $(QEMU64_FLAGS) -gdb tcp::$(GDB_PORT) -S

gdb64:
	$(GDB) $(KERNEL64_BUILD)/kernel.elf \
	-ex "set architecture i386:x86-64" \
	-ex "target remote :$(GDB_PORT)" \
	-ex "break kernel_main" \
	-ex "continue"

# 우리 코드의 빌드 결과와 이미지. 외부 소스와 그 빌드 결과(PORT_DIRS)는 남김
PORT_DIRS = tcc musl musl64 busybox busybox64

clean:
	@test ! -d $(BUILD) || find $(BUILD) -mindepth 1 -maxdepth 1 $(PORT_DIRS:%=! -name %) -exec rm -rf {} +
	rm -rf $(TCC_BUILD)/*.o $(TCC_BUILD)/*.a $(TCC_BUILD)/lib64

distclean:
	rm -rf $(BUILD)

# busybox 소스 트리(build/busybox, build/busybox64)에는 init.d 같은 디렉터리가 있어서 제외
-include $(shell find $(BUILD) -path '$(BUILD)/busybox*' -prune -o -name '*.d' -type f -print 2>/dev/null)
