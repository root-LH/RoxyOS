# make compat: 남이 만든 Linux 프로그램이 돌아가는지 보는 시험 재료를 이미지에 더함 (ROADMAP 단계 13 E0).
# 기본 빌드(make)에는 없음. Makefile이 include하며, 경로는 모두 저장소 루트 기준.
#
#   musl     linux/의 시험 프로그램 (/linux, /linux64)과 ld.so
#   busybox  /bin/busybox, /bin/busybox64 (/bin/wget의 https도 이것을 부름)
#   glibc    /glibc의 시험 프로그램과 호스트의 glibc (os64.img만)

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
$(LINUX64_PATH): ports/compat.mk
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

# ---- 이미지에 더하기 ----

LINUX64_FILES = $(foreach p,$(LINUX64_PROGS),/linux64/$(p) $(LINUX64_BUILD)/$(p)) \
                $(foreach p,$(DYN_PROGS),/linux64/dyn/$(p) $(LINUX64_BUILD)/dyn/$(p)) \
                $(foreach l,$(DYN_LIBS),/usr/lib64/$(l).so $(LINUX64_BUILD)/lib/$(l).so) \
                $(LINUX64_INTERP) $(MUSL64_SO) /etc/ld-musl-x86_64.path $(LINUX64_PATH) \
                /bin/busybox64 $(BUSYBOX64_BIN)
LINUX64_DEPS  = $(LINUX64_ELFS) $(DYN64_ELFS) $(DYN64_SOS) $(MUSL64_SO) $(LINUX64_PATH) $(BUSYBOX64_BIN)

COMPAT_FILES = $(foreach p,$(LINUX_PROGS),/linux/$(p) $(LINUX_BUILD)/$(p)) \
               $(foreach p,$(DYN_PROGS),/linux/dyn/$(p) $(LINUX_BUILD)/dyn/$(p)) \
               $(foreach l,$(DYN_LIBS),/usr/lib/$(l).so $(LINUX_BUILD)/lib/$(l).so) \
               $(LINUX_INTERP) $(MUSL_SO) \
               /bin/busybox $(BUSYBOX_BIN) \
               $(LINUX64_FILES)
COMPAT_DEPS  = $(LINUX_ELFS) $(DYN_ELFS) $(DYN_SOS) $(MUSL_SO) $(BUSYBOX_BIN) $(LINUX64_DEPS) $(GLIBC_ELFS)
COMPAT_STAMP = $(BUILD)/compat.stamp

compat: $(COMPAT_STAMP)

# os.img를 먼저: os64.img가 더 새것이어야 다음 make가 os64.img를 os.img에서 다시 만들지 않음.
# 그 뒤 우리 소스가 바뀌어 make가 이미지를 갱신하면 os.img에 넣은 것은 남지만(os64.img로도 복사됨)
# /glibc와 그 라이브러리는 os64.img에서 빠짐: make compat을 다시 실행
$(COMPAT_STAMP): $(BUILD)/os.img $(BUILD)/os64.img $(COMPAT_DEPS) tools/fsadd.py
	python3 tools/fsadd.py $(BUILD)/os.img $(COMPAT_FILES)
	python3 tools/fsadd.py $(BUILD)/os64.img $(COMPAT_FILES) $(GLIBC_FILES)
	touch $@
