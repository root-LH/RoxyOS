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

.PHONY: all user user64 tcc linux linux64 busybox run debug gdb run64 debug64 gdb64 clean distclean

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

# ---- 외부 소스 (tcc, musl, busybox) ----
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

# ---- Linux 프로그램 (ROADMAP 10): musl로 정적 빌드한 i386 ELF를 수정 없이 실행 ----
# musl 공식 릴리스를 받아 호스트 gcc -m32로 libc.a를 만들고 build/musl/sysroot에 설치.
# linux/*.c 하나가 프로그램 하나 → 이미지의 /linux/<이름>. RoxyOS libc가 아니라 musl을 쓰므로
# 모든 호출이 Linux 시스템 콜 ABI를 거침 (커널이 Linux처럼 동작하는지 시험)
# 호스트에 32비트 libgcc가 없어서 64비트 나눗셈·실수 변환은 우리 libc의 int64.o, fpconv.o로 대신함
MUSL_VERSION = 1.2.5
MUSL_TARBALL = musl-$(MUSL_VERSION).tar.gz
MUSL_URL     = https://musl.libc.org/releases/$(MUSL_TARBALL)
MUSL_SHA256  = a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4
MUSL_BUILD   = $(BUILD)/musl
MUSL_ROOT    = $(MUSL_BUILD)/sysroot
MUSL_LIBC    = $(MUSL_ROOT)/lib/libc.a
MUSL_SO      = $(MUSL_ROOT)/lib/libc.so
MUSL_CRT     = $(MUSL_ROOT)/lib/crt1.o $(MUSL_ROOT)/lib/crti.o
MUSL_CRTN    = $(MUSL_ROOT)/lib/crtn.o
LINUX_RT     = $(USER_BUILD)/lib/int64.o $(USER_BUILD)/lib/fpconv.o

LINUX_BUILD  = $(BUILD)/linux
LINUX_PROGS := $(basename $(notdir $(wildcard linux/*.c)))
LINUX_ELFS   = $(LINUX_PROGS:%=$(LINUX_BUILD)/%)
# -U_FORTIFY_SOURCE: Ubuntu gcc가 기본으로 켜는 __*_chk 호출은 musl에 없음
LINUX_CFLAGS = -m32 -O2 -Wall -Wextra -fno-pie -fno-stack-protector -U_FORTIFY_SOURCE \
               -nostdinc -isystem $(MUSL_ROOT)/include -isystem $(GCC_INCLUDE) -MMD -MP

$(MUSL_BUILD)/$(MUSL_TARBALL):
	@mkdir -p $(@D)
	$(FETCH) -o $@.part $(MUSL_URL)
	echo "$(MUSL_SHA256)  $@.part" | sha256sum -c --quiet
	mv $@.part $@

# libc.so에 넣을 libgcc 대용: int64·fpconv(우리 libc)와 linux/rt/*.c를 -fPIC로 따로 빌드
MUSL_RT      = $(MUSL_BUILD)/rt/int64.o $(MUSL_BUILD)/rt/fpconv.o \
               $(patsubst linux/rt/%.c,$(MUSL_BUILD)/rt/%.o,$(wildcard linux/rt/*.c))

$(MUSL_BUILD)/rt/%.o: user/lib/%.c
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -fPIC -c $< -o $@

$(MUSL_BUILD)/rt/%.o: linux/rt/%.c
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -fPIC -c $< -o $@

# 정적 libc.a와 공유 libc.so (= 동적 링커 /lib/ld-musl-i386.so.1). CROSS_COMPILE은 configure가
# 무시하므로 AR/RANLIB을 make에 직접 넘김. LIBCC: libc.so가 쓰는 64비트 나눗셈 등.
# syslibdir: 호스트 /lib에 ld-musl 링크를 설치하지 않도록 sysroot 안으로
# $(call build_musl,작업 디렉터리,i386 또는 x86_64,-m32 또는 -m64,LIBCC)
define build_musl
	rm -rf $(1)/sysroot
	mkdir -p $(1)
	@echo "musl $(MUSL_VERSION) ($(2)): $(1)/build.log"
	@$(PORT_TMP); LOG=$(abspath $(1))/build.log; \
	tar -xzf $(MUSL_BUILD)/$(MUSL_TARBALL) -C $$T; cd $$T/musl-$(MUSL_VERSION); \
	{ ./configure --target=$(2) --prefix=$(abspath $(1))/sysroot \
	      --syslibdir=$(abspath $(1))/sysroot/lib --disable-wrapper CC="$(CC) $(3)" && \
	  $(PORT_MAKE) AR=$(AR) RANLIB=ranlib LIBCC="$(4)" install; } > $$LOG 2>&1 || \
	    { tail -20 $$LOG; exit 1; }
	touch $@
endef

$(MUSL_SO): $(MUSL_BUILD)/$(MUSL_TARBALL) $(MUSL_RT)
	$(call build_musl,$(MUSL_BUILD),i386,-m32,$(abspath $(MUSL_RT)))

$(MUSL_LIBC): $(MUSL_SO)
	@test -f $@ && touch $@

$(LINUX_BUILD)/%.o: linux/%.c $(MUSL_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX_CFLAGS) -c $< -o $@

$(LINUX_BUILD)/%: $(LINUX_BUILD)/%.o $(MUSL_LIBC) $(LINUX_RT)
	$(LD) -m elf_i386 -static -s -o $@ $(MUSL_CRT) $< $(MUSL_LIBC) $(LINUX_RT) $(MUSL_CRTN)

# 동적 링크 (L5c): linux/dyn/*.c → /linux/dyn/<이름>, PT_INTERP = /lib/ld-musl-i386.so.1.
# 이름이 pie로 시작하면 PIE, spie로 시작하면 static-pie (인터프리터 없는 ET_DYN).
# linux/lib/*.c → /usr/lib/<이름>.so (musl 기본 검색 경로). dyn 프로그램은 전부 linux/lib의
# 라이브러리 중 이름이 lib로 시작하는 것(링크 때 의존성)과 링크하고, 나머지(plugin*)는 dlopen용
LINUX_INTERP = /lib/ld-musl-i386.so.1
DYN_PROGS   := $(basename $(notdir $(wildcard linux/dyn/*.c)))
DYN_ELFS     = $(DYN_PROGS:%=$(LINUX_BUILD)/dyn/%)
DYN_LIBS    := $(basename $(notdir $(wildcard linux/lib/*.c)))
DYN_SOS      = $(DYN_LIBS:%=$(LINUX_BUILD)/lib/%.so)
DYN_LINKED   = $(filter $(LINUX_BUILD)/lib/lib%,$(DYN_SOS))

$(LINUX_BUILD)/lib/%.o: linux/lib/%.c $(MUSL_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX_CFLAGS) -fPIC -c $< -o $@

$(LINUX_BUILD)/lib/%.so: $(LINUX_BUILD)/lib/%.o $(MUSL_SO)
	$(LD) -m elf_i386 -shared -soname $(notdir $@) -o $@ $< -L$(MUSL_ROOT)/lib -lc

$(LINUX_BUILD)/dyn/pie%.o: linux/dyn/pie%.c $(MUSL_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX_CFLAGS) -fPIE -c $< -o $@

$(LINUX_BUILD)/dyn/spie%.o: linux/dyn/spie%.c $(MUSL_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX_CFLAGS) -fPIE -c $< -o $@

$(LINUX_BUILD)/dyn/%.o: linux/dyn/%.c $(MUSL_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX_CFLAGS) -c $< -o $@

$(LINUX_BUILD)/dyn/spie%: $(LINUX_BUILD)/dyn/spie%.o $(MUSL_LIBC) $(LINUX_RT)
	$(LD) -m elf_i386 -static -pie --no-dynamic-linker -z text -s -o $@ \
	    $(MUSL_ROOT)/lib/rcrt1.o $(MUSL_ROOT)/lib/crti.o $< $(MUSL_LIBC) $(MUSL_RT) $(MUSL_CRTN)

$(LINUX_BUILD)/dyn/pie%: $(LINUX_BUILD)/dyn/pie%.o $(MUSL_SO) $(DYN_LINKED)
	$(LD) -m elf_i386 -pie -dynamic-linker $(LINUX_INTERP) -s -o $@ \
	    $(MUSL_ROOT)/lib/Scrt1.o $(MUSL_ROOT)/lib/crti.o $< \
	    -L$(LINUX_BUILD)/lib $(DYN_LINKED:$(LINUX_BUILD)/lib/lib%.so=-l%) -L$(MUSL_ROOT)/lib -lc $(MUSL_CRTN)

$(LINUX_BUILD)/dyn/%: $(LINUX_BUILD)/dyn/%.o $(MUSL_SO) $(DYN_LINKED)
	$(LD) -m elf_i386 -dynamic-linker $(LINUX_INTERP) -s -o $@ \
	    $(MUSL_CRT) $< -L$(LINUX_BUILD)/lib $(DYN_LINKED:$(LINUX_BUILD)/lib/lib%.so=-l%) \
	    -L$(MUSL_ROOT)/lib -lc $(MUSL_CRTN)

.SECONDARY: $(LINUX_ELFS:%=%.o) $(DYN_ELFS:%=%.o) $(DYN_SOS:%.so=%.o)

linux: $(LINUX_ELFS) $(DYN_ELFS) $(DYN_SOS) linux64

# ---- x86-64 Linux 프로그램 (64-3): 같은 linux/ 소스를 -m64로 ----
# musl을 x86_64로 한 번 더 빌드(build/musl64). linux/*.c → /linux64/, linux/dyn → /linux64/dyn/,
# linux/lib → /usr/lib64/*.so (/usr/lib에는 i386 것이 있으므로 /etc/ld-musl-x86_64.path로 알려 줌),
# linux/x86_64/*.c는 64비트에만 있는 것. x86-64 커널에서만 실행됨 (i386 커널에서는 ENOEXEC).
# 64비트 libgcc는 호스트 gcc에 있으므로 int64·fpconv 대용이 필요 없음
MUSL64_BUILD   = $(BUILD)/musl64
MUSL64_ROOT    = $(MUSL64_BUILD)/sysroot
MUSL64_LIBC    = $(MUSL64_ROOT)/lib/libc.a
MUSL64_SO      = $(MUSL64_ROOT)/lib/libc.so
MUSL64_CRT     = $(MUSL64_ROOT)/lib/crt1.o $(MUSL64_ROOT)/lib/crti.o
MUSL64_CRTN    = $(MUSL64_ROOT)/lib/crtn.o
LIBGCC64      := $(shell $(CC) -m64 -print-libgcc-file-name)

LINUX64_BUILD  = $(BUILD)/linux64
LINUX64_ONLY  := $(basename $(notdir $(wildcard linux/x86_64/*.c)))
LINUX64_PROGS  = $(LINUX_PROGS) $(LINUX64_ONLY)
LINUX64_ELFS   = $(LINUX64_PROGS:%=$(LINUX64_BUILD)/%)
DYN64_ELFS     = $(DYN_PROGS:%=$(LINUX64_BUILD)/dyn/%)
DYN64_SOS      = $(DYN_LIBS:%=$(LINUX64_BUILD)/lib/%.so)
DYN64_LINKED   = $(filter $(LINUX64_BUILD)/lib/lib%,$(DYN64_SOS))
DYN64_LIBS     = -L$(LINUX64_BUILD)/lib $(DYN64_LINKED:$(LINUX64_BUILD)/lib/lib%.so=-l%) -L$(MUSL64_ROOT)/lib -lc
LINUX64_INTERP = /lib/ld-musl-x86_64.so.1
LINUX64_PATH   = $(LINUX64_BUILD)/ld-musl-x86_64.path
LINUX64_CFLAGS = -m64 -O2 -Wall -Wextra -fno-pie -fno-stack-protector -U_FORTIFY_SOURCE \
                 -nostdinc -isystem $(MUSL64_ROOT)/include -isystem $(GCC_INCLUDE) -MMD -MP
LINUX64_LD     = $(LD) -m elf_x86_64 -z noexecstack -s

$(MUSL64_SO): $(MUSL_BUILD)/$(MUSL_TARBALL)
	$(call build_musl,$(MUSL64_BUILD),x86_64,-m64,$(LIBGCC64))

# ld.so가 라이브러리를 찾는 곳. etc/에 두면 Windows 체크아웃에서 CRLF가 붙어 musl이 못 읽으므로 생성
$(LINUX64_PATH): Makefile
	@mkdir -p $(@D)
	echo /usr/lib64 > $@

$(MUSL64_LIBC): $(MUSL64_SO)
	@test -f $@ && touch $@

$(LINUX64_BUILD)/%.o: linux/%.c $(MUSL64_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX64_CFLAGS) -c $< -o $@

$(LINUX64_BUILD)/%.o: linux/x86_64/%.c $(MUSL64_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX64_CFLAGS) -c $< -o $@

$(LINUX64_BUILD)/lib/%.o: linux/lib/%.c $(MUSL64_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX64_CFLAGS) -fPIC -c $< -o $@

$(LINUX64_BUILD)/dyn/pie%.o: linux/dyn/pie%.c $(MUSL64_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX64_CFLAGS) -fPIE -c $< -o $@

$(LINUX64_BUILD)/dyn/spie%.o: linux/dyn/spie%.c $(MUSL64_LIBC)
	@mkdir -p $(@D)
	$(CC) $(LINUX64_CFLAGS) -fPIE -c $< -o $@

$(LINUX64_BUILD)/%: $(LINUX64_BUILD)/%.o $(MUSL64_LIBC)
	$(LINUX64_LD) -static -o $@ $(MUSL64_CRT) $< $(MUSL64_LIBC) $(LIBGCC64) $(MUSL64_LIBC) $(MUSL64_CRTN)

$(LINUX64_BUILD)/lib/%.so: $(LINUX64_BUILD)/lib/%.o $(MUSL64_SO)
	$(LINUX64_LD) -shared -soname $(notdir $@) -o $@ $< -L$(MUSL64_ROOT)/lib -lc

$(LINUX64_BUILD)/dyn/spie%: $(LINUX64_BUILD)/dyn/spie%.o $(MUSL64_LIBC)
	$(LINUX64_LD) -static -pie --no-dynamic-linker -z text -o $@ $(MUSL64_ROOT)/lib/rcrt1.o \
	    $(MUSL64_ROOT)/lib/crti.o $< $(MUSL64_LIBC) $(LIBGCC64) $(MUSL64_LIBC) $(MUSL64_CRTN)

$(LINUX64_BUILD)/dyn/pie%: $(LINUX64_BUILD)/dyn/pie%.o $(MUSL64_SO) $(DYN64_LINKED)
	$(LINUX64_LD) -pie -dynamic-linker $(LINUX64_INTERP) -o $@ $(MUSL64_ROOT)/lib/Scrt1.o \
	    $(MUSL64_ROOT)/lib/crti.o $< $(DYN64_LIBS) $(MUSL64_CRTN)

$(LINUX64_BUILD)/dyn/%: $(LINUX64_BUILD)/dyn/%.o $(MUSL64_SO) $(DYN64_LINKED)
	$(LINUX64_LD) -dynamic-linker $(LINUX64_INTERP) -o $@ $(MUSL64_CRT) $< $(DYN64_LIBS) $(MUSL64_CRTN)

.SECONDARY: $(LINUX64_ELFS:%=%.o) $(DYN64_ELFS:%=%.o) $(DYN64_SOS:%.so=%.o)

linux64: $(LINUX64_ELFS) $(DYN64_ELFS) $(DYN64_SOS) $(GLIBC_ELFS)

# ---- glibc (64-5): 호스트 배포판의 gcc가 평소처럼 만드는 동적 x86-64 프로그램 → /glibc/ ----
# linux/의 시험 프로그램(musl용과 같은 소스)과 linux/glibc/*. 로더와 라이브러리는 호스트의 파일을
# 그대로 이미지에 넣음 (/lib64, /lib/x86_64-linux-gnu). C++ 시험은 g++가 있을 때만
GLIBC_BUILD  = $(BUILD)/glibc
GLIBC_SHARED = hello l1test l3test l5test l6test l8test l9test threadtest
GLIBC_ONLY  := $(basename $(notdir $(wildcard linux/glibc/*.c)))
GLIBC_CXX   := $(if $(shell command -v g++),$(basename $(notdir $(wildcard linux/glibc/*.cc))))
GLIBC_PROGS  = $(GLIBC_SHARED) $(GLIBC_ONLY) $(GLIBC_CXX)
GLIBC_ELFS   = $(GLIBC_PROGS:%=$(GLIBC_BUILD)/%)
GLIBC_LIBS   = libc.so.6 libm.so.6 libgcc_s.so.1 $(if $(GLIBC_CXX),libstdc++.so.6)
GLIBC_LDSO   = ld-linux-x86-64.so.2
GLIBC_CFLAGS = -m64 -O2 -Wall -Wextra -MMD -MP -DLINUX_DIR='"/glibc"'
glibc_file   = $(realpath $(shell $(CC) -m64 -print-file-name=$(1)))
GLIBC_FILES := $(foreach p,$(GLIBC_PROGS),/glibc/$(p) $(GLIBC_BUILD)/$(p)) \
               /lib64/$(GLIBC_LDSO) $(call glibc_file,$(GLIBC_LDSO)) \
               $(foreach l,$(GLIBC_LIBS),/lib/x86_64-linux-gnu/$(l) $(call glibc_file,$(l)))

$(GLIBC_BUILD)/%: linux/%.c
	@mkdir -p $(@D)
	$(CC) $(GLIBC_CFLAGS) -o $@ $<

$(GLIBC_BUILD)/%: linux/glibc/%.c
	@mkdir -p $(@D)
	$(CC) $(GLIBC_CFLAGS) -o $@ $<

$(GLIBC_BUILD)/%: linux/glibc/%.cc
	@mkdir -p $(@D)
	g++ $(GLIBC_CFLAGS) -o $@ $<

# ---- busybox (L6): 정적 i386 busybox → /bin/busybox ----
# musl과 같이 릴리스를 받아(SHA-256 확인) defconfig + ports/busybox/config로 설정하고, tools/musl-cc
# (musl 헤더 + 호스트 Linux UAPI 헤더, libc.a로 정적 링크)로 빌드. 애플릿 링크가 없어서
# `busybox ls` 처럼 부르거나 `busybox sh` 안에서 이름만으로 부름 (FEATURE_SH_STANDALONE)
BUSYBOX_VERSION = 1.36.1
BUSYBOX_TARBALL = busybox-$(BUSYBOX_VERSION).tar.bz2
BUSYBOX_URL     = https://busybox.net/downloads/$(BUSYBOX_TARBALL)
BUSYBOX_SHA256  = b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
BUSYBOX_BUILD   = $(BUILD)/busybox
BUSYBOX_BIN     = $(BUSYBOX_BUILD)/busybox
BUSYBOX64_BUILD = $(BUILD)/busybox64
BUSYBOX64_BIN   = $(BUSYBOX64_BUILD)/busybox
# <작업 디렉터리>/uapi: linux/·asm/·asm-generic/·mtd/ 헤더. asm은 호스트(x86_64) 것이지만 __i386__이면 32비트 정의를 고름
HOST_ASM_DIR   := /usr/include/$(shell $(CC) -dumpmachine)/asm

$(BUSYBOX_BUILD)/$(BUSYBOX_TARBALL):
	@mkdir -p $(@D)
	$(FETCH) -o $@.part $(BUSYBOX_URL)
	echo "$(BUSYBOX_SHA256)  $@.part" | sha256sum -c --quiet
	mv $@.part $@

# $(call build_busybox,작업 디렉터리,-m32 또는 -m64,musl sysroot,libgcc 대용)
define build_busybox
	@mkdir -p $(1)
	@echo "busybox $(BUSYBOX_VERSION) ($(2)): $(1)/build.log"
	@$(PORT_TMP); LOG=$(abspath $(1))/build.log; SRC=$$T/busybox-$(BUSYBOX_VERSION); \
	tar -xjf $(BUSYBOX_BUILD)/$(BUSYBOX_TARBALL) -C $$T; \
	mkdir $$T/uapi; \
	ln -s /usr/include/linux /usr/include/asm-generic /usr/include/mtd $(HOST_ASM_DIR) $$T/uapi/; \
	install -m 755 tools/musl-cc $$T/musl-cc; \
	export MUSL_ARCH=$(2) MUSL_ROOT=$(abspath $(3)) MUSL_UAPI=$$T/uapi MUSL_RT="$(abspath $(4))"; \
	{ $(PORT_MAKE) -C $$SRC defconfig && \
	  python3 tools/kconfig.py $$SRC/.config ports/busybox/config && \
	  yes '' | $(PORT_MAKE) -C $$SRC oldconfig && \
	  $(PORT_MAKE) -C $$SRC CC=$$T/musl-cc HOSTCC=$(CC) busybox; } > $$LOG 2>&1 || \
	    { tail -30 $$LOG; exit 1; }; \
	cp $$SRC/busybox $@
endef

# int64·fpconv는 build/user가 아니라 musl용 것을 씀: make clean 뒤에 다시 빌드되지 않도록
BUSYBOX_RT = $(MUSL_BUILD)/rt/int64.o $(MUSL_BUILD)/rt/fpconv.o

$(BUSYBOX_BIN): $(BUSYBOX_BUILD)/$(BUSYBOX_TARBALL) ports/busybox/config tools/musl-cc tools/kconfig.py \
                $(MUSL_LIBC) $(BUSYBOX_RT)
	$(call build_busybox,$(BUSYBOX_BUILD),-m32,$(MUSL_ROOT),$(BUSYBOX_RT))

# x86-64 busybox (64-3) → /bin/busybox64
$(BUSYBOX64_BIN): $(BUSYBOX_BUILD)/$(BUSYBOX_TARBALL) ports/busybox/config tools/musl-cc tools/kconfig.py \
                  $(MUSL64_LIBC)
	$(call build_busybox,$(BUSYBOX64_BUILD),-m64,$(MUSL64_ROOT),$(LIBGCC64))

busybox: $(BUSYBOX_BIN) $(BUSYBOX64_BIN)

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

LINUX64_FILES = $(foreach p,$(LINUX64_PROGS),/linux64/$(p) $(LINUX64_BUILD)/$(p)) \
                $(foreach p,$(DYN_PROGS),/linux64/dyn/$(p) $(LINUX64_BUILD)/dyn/$(p)) \
                $(foreach l,$(DYN_LIBS),/usr/lib64/$(l).so $(LINUX64_BUILD)/lib/$(l).so) \
                $(LINUX64_INTERP) $(MUSL64_SO) /etc/ld-musl-x86_64.path $(LINUX64_PATH) \
                /bin/busybox64 $(BUSYBOX64_BIN)
LINUX64_DEPS  = $(LINUX64_ELFS) $(DYN64_ELFS) $(DYN64_SOS) $(MUSL64_SO) $(LINUX64_PATH) $(BUSYBOX64_BIN)

IMG_FILES = $(foreach p,$(USER_PROGS),/bin/$(p) $(USER_BUILD)/$(p).elf) \
            $(foreach f,$(ETC_FILES),/$(f) $(f)) \
            $(foreach h,$(DEV_HEADERS),/usr/include/$(patsubst user/include/%,%,$(patsubst kernel/include/uapi/%,%,$(h))) $(h)) \
            $(foreach l,$(DEV_LIBS),/usr/lib/$(notdir $(l)) $(l)) \
            $(foreach p,$(LINUX_PROGS),/linux/$(p) $(LINUX_BUILD)/$(p)) \
            $(foreach p,$(DYN_PROGS),/linux/dyn/$(p) $(LINUX_BUILD)/dyn/$(p)) \
            $(foreach l,$(DYN_LIBS),/usr/lib/$(l).so $(LINUX_BUILD)/lib/$(l).so) \
            $(LINUX_INTERP) $(MUSL_SO) \
            /bin/busybox $(BUSYBOX_BIN) \
            $(LINUX64_FILES) \
            /bin/tcc $(USER_BUILD)/tcc.elf \
            /usr/lib/tcc/libtcc1.a $(TCC_BUILD)/libtcc1.a \
            $(foreach h,$(TCC_HEADERS),/usr/lib/tcc/include/$(h) $(TCC_SRC)/include/$(h)) \
            $(SRC_FILES)

$(BUILD)/os.img: $(BUILD)/stage1.bin $(BUILD)/stage2.bin $(BUILD)/kernel-boot.elf \
                 $(USER_ELFS) $(LINUX_ELFS) $(DYN_ELFS) $(DYN_SOS) $(MUSL_SO) $(BUSYBOX_BIN) $(LINUX64_DEPS) $(DEV_HEADERS) $(DEV_LIBS) $(TCC_FILES) $(SRC_DEPS) $(ETC_FILES) \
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
#   /glibc      glibc에 동적 링크된 시험 프로그램
USER64_FILES = $(foreach p,$(USER_PROGS) tcc,/bin/$(p) $(USER64_BUILD)/$(p).elf /bin32/$(p) $(USER_BUILD)/$(p).elf) \
               /bin/i386-tcc $(USER_BUILD)/tcc.elf \
               /usr/lib64/libc.a $(USER64_LIBC) /usr/lib64/crt0.o $(USER64_BUILD)/crt0.o \
               /usr/lib64/tcc/libtcc1.a $(TCC_BUILD)/lib64/libtcc1.a \
               $(foreach h,$(TCC_HEADERS),/usr/lib64/tcc/include/$(h) $(TCC_SRC)/include/$(h)) \
               /usr/src/arch.mk ports/selfhost/arch-x86_64.mk \
               $(GLIBC_FILES)

$(BUILD)/os64.img: $(BUILD)/os.img $(KERNEL64_BUILD)/kernel-boot.elf $(filter-out /%,$(USER64_FILES))
	cp $(BUILD)/os.img $@
	dd if=$(KERNEL64_BUILD)/kernel-boot.elf of=$@ bs=512 seek=$(KERNEL_LBA) conv=notrunc
	python3 tools/fsadd.py $@ $(USER64_FILES)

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
