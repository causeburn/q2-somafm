# SomaFM for the Shanling Q2. `make ROOTFS=dir` builds dist/q2-somafm.zip for the Q2 (dir: a Q2 Pod
# rootfs.squashfs unpacked; HEADERS: mipsel glibc headers, Debian's libc6-dev-mipsel-cross).
# `make host` builds it for this computer under ASan and UBSan; `make check` runs the checks.
ROOTFS ?= $(HOME)/.cache/q2/rootfs
HEADERS ?= /usr/mipsel-linux-gnu/include
VERSION := $(shell cat VERSION)
WARN = -std=gnu11 -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -D_LARGEFILE64_SOURCE -Wall -Wextra -Werror -Wno-unused-parameter \
       -Wno-format-truncation -DVERSION='"$(VERSION)"'
Q2 = clang --target=mipsel-linux-gnu -nostdlibinc -isystem build/inc -isystem $(HEADERS) -march=mips32r2 -mabi=32 -mfp64 -mnan=2008 \
     -mabs=2008 -fno-strict-aliasing -O2 $(WARN)
D = dist/.somafm
FILES = q2app run icon.png icon-40.png pane.png cacert.pem LICENSE
all: dist/q2-somafm.zip
build/%.o: src/%.c src/qr.h VERSION
	@mkdir -p build/inc/gnu && touch build/inc/gnu/stubs-o32_hard_2008.h # the one header Debian leaves out
	$(Q2) -c $< -o $@
$(D)/q2-somafm: build/somafm.o build/crt-q2.o
	@mkdir -p $(D)
	ld.lld -m elf32ltsmip -e __start --dynamic-linker /lib/ld-linux-mipsn8.so.1 --image-base=0x400000 -z noexecstack \
	    --hash-style=sysv --build-id=none -s -o $@ $^ $(ROOTFS)/lib/libc.so.6 $(ROOTFS)/lib/libpthread.so.0 \
	    $(ROOTFS)/lib/libgcc_s.so.1 $(ROOTFS)/usr/lib/libcurl.so.4 $(ROOTFS)/lib/ld-linux-mipsn8.so.1
dist/q2-somafm.zip: $(D)/q2-somafm $(FILES)
	cp $(FILES) $(D)/ && mv $(D)/LICENSE $(D)/LICENSE.txt
	chmod 755 $(D)/run $(D)/q2-somafm
	cd dist && rm -f q2-somafm.zip && zip -qXr q2-somafm.zip .somafm
	@ls -l $@
host: build/host
build/host: src/somafm.c src/qr.h VERSION
	@mkdir -p build
	gcc $(WARN) -g -O1 -fsanitize=address,undefined -o $@ src/somafm.c -lcurl -lpthread
check: build/host
	sh -n run
	python3 tests/check.py build/host
	PART=leave python3 tests/check.py build/host
clean:
	rm -rf build dist
.PHONY: all host check clean
