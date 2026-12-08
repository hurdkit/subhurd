# subhurd: many ephemeral and persistent GNU/Hurd subhurds on one
# Debian/Hurd VM (stuff/design/ is the design; read it first).
#
# Built with the x86_64-gnu cross prefix that hurdkit's toolchain stage
# leaves in ~/opt/x86_64-gnu; the binaries run on the top-level Hurd
# inside the VM.  HURDKIT_DIR points at the local hurdkit checkout
# (override with HURDKIT_DIR=/path); HURD derives from it and points
# at its 3p/hurd tree, which is only ever read: the delta store
# builds out of tree until the subtree merge (patches/0001 records
# the in-tree registration for later).
#
# `make` builds and checks.  Nothing here runs on this host: running the
# delta unit test or a subhurd needs the VM, which is the Phase 1/2 gate
# in 06-verification.md, and the stop point of this session.

PREFIX ?= $(HOME)/opt/x86_64-gnu
HURDKIT_DIR ?= $(HOME)/src/hurdkit-4
HURD ?= $(HURDKIT_DIR)/3p/hurd
HOSTCC ?= cc

# Specialized Hurd boot binary with delta store support.  Built out of tree
# from a copy of $(HURD) with patches/0001-libstore-delta-store.patch applied,
# so the pinned checkout is never modified.  The result is a Hurd ELF binary
# that runs inside the VM; subhurd-boot invokes $BASE/bin/boot.
BOOT_BUILD ?= $(CURDIR)/build/hurd-boot
BOOT_STAMP ?= $(BOOT_BUILD)/.boot-built
BOOT ?= $(BOOT_BUILD)/boot/boot

CC = $(PREFIX)/bin/x86_64-gnu-gcc
CFLAGS ?= -O2 -g -Wall -Wextra
HFLAGS = -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64

STOREINC = -I$(HURD)/libstore
LIBDIR = $(PREFIX)/lib

TOOLS = tcpsplice subhurd-gate subhurd-init
SCRIPTS = subhurd-add subhurd-del subhurd-list subhurd-boot subhurd-diff \
	  subhurd-net-setup

# libstore sources, compiled out of tree from the pristine 3p checkout.
# Only the classes the delta store and its test actually reach are
# needed; gunzip/bunzip2 need zlib/bz2 the toolchain does not build,
# and std.c is not linked because the test passes its own class list.
LIBSTORE_SRCS = create.c derive.c make.c rdwr.c set.c enc.c encode.c \
		decode.c clone.c argp.c kids.c flags.c typed.c file.c copy.c \
		unknown.c url.c open.c stripe.c remap.c device.c
LIBSTORE_OBJS = $(patsubst %.c,build/libstore/%.o,$(LIBSTORE_SRCS))

all: $(TOOLS) build/tests/test-delta build/delta-seed boot

tcpsplice subhurd-gate: %: %.c
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $<

# subhurd-init talks to the exec server and the kernel directly
# (exec_exec/task_create for the fresh-task /hurd/init start), so it
# links the Hurd user libraries; the host test build (test-init) is
# unaffected and compiles the same source without them.
subhurd-init: subhurd-init.c
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $< -lhurduser -lmachuser

build/libstore/%.o: $(HURD)/libstore/%.c
	@mkdir -p build/libstore
	$(CC) $(CFLAGS) $(HFLAGS) $(STOREINC) -c $< -o $@

build/tests/test-delta: delta/delta.c tests/test-delta.c $(LIBSTORE_OBJS)
	@mkdir -p build/tests
	$(CC) $(CFLAGS) $(HFLAGS) $(STOREINC) -o $@ delta/delta.c \
	  tests/test-delta.c $(LIBSTORE_OBJS) -L$(LIBDIR) \
	  -lshouldbeinlibc -liohelp -lihash -lhurduser -lmachuser

# delta-seed: writes a clean ext2 superblock into a fresh subhurd delta
# so the subhurd's ext2fs.static mounts writable (see delta/delta-seed.c
# for why this is data-side and not an option).
build/delta-seed: delta/delta-seed.c delta/delta.c $(LIBSTORE_OBJS)
	@mkdir -p build
	$(CC) $(CFLAGS) $(HFLAGS) $(STOREINC) -o $@ delta/delta-seed.c \
	  delta/delta.c $(LIBSTORE_OBJS) -L$(LIBDIR) \
	  -lshouldbeinlibc -liohelp -lihash -lhurduser -lmachuser

# Build the specialized `boot` (delta store support) out of tree from a patched
# copy of $(HURD).  The pinned checkout is read-only and is only ever copied.
boot: $(BOOT_STAMP)

$(BOOT_STAMP): $(HURD)/configure.ac patches/0001-libstore-delta-store.patch
	rm -rf $(BOOT_BUILD)
	cp -a $(HURD) $(BOOT_BUILD)
	cd $(BOOT_BUILD) && patch -p1 < $(CURDIR)/patches/0001-libstore-delta-store.patch
	cd $(BOOT_BUILD) && autoreconf -i
	cd $(BOOT_BUILD) && PATH="$(PREFIX)/bin:$$PATH" ./configure \
	  --host=x86_64-gnu --build="$$(./config.guess)" \
	  CC="$(PREFIX)/bin/x86_64-gnu-gcc" --without-parted
	cd $(BOOT_BUILD) && PATH="$(PREFIX)/bin:$$PATH" $(MAKE) boot \
	  LDLIBS="-lpthread -lhurduser -lmachuser"
	# Re-link boot with --whole-archive libstore.a so the delta store class
	# (registered via the store_std_classes ELF section) is embedded in the
	# executable itself.  Otherwise boot dynamically resolves libstore.so at
	# runtime on the VM, which lacks the delta class.
	cd $(BOOT_BUILD)/boot && PATH="$(PREFIX)/bin:$$PATH" $(CC) $(CFLAGS) -std=gnu99 -uargp_program_bug_address -o boot \
	  boot.o notifyServer.o deviceServer.o ioServer.o io_replyUser.o device_replyUser.o \
	  termServer.o boot_script.o userland-boot.o machServer.o mach_hostServer.o \
	  gnumachServer.o task_notifyServer.o \
	  -Wl,--whole-archive ../libstore/libstore.a -Wl,--no-whole-archive \
	  ../libhurdbugaddr/libhurdbugaddr.a ../libshouldbeinlibc/libshouldbeinlibc.a \
	  ../libihash/libihash.a -lpthread -lhurduser -lmachuser
	touch $@

check: all tests/test-init
	./tests/test-init
	@for s in $(SCRIPTS); do sh -n $$s || exit 1; done
	@sh -n subhurd.boot || exit 1
	@echo "sh -n: OK"
	@file $(TOOLS) build/tests/test-delta $(BOOT) | sed 's/, BuildID.*//'
	@echo "Hurd ELF only; the run gates (tests, boot, ssh) need the VM"

# Full-stack smoke test on a throwaway hurdkit-4 VM overlay: deploy,
# net-setup --apply, two persistent subhurds, gate cold-boot login,
# hostfwd login, teardown.  Env: SMOKE_SSH_PORT (default 5657),
# SMOKE_NAME (default subhurdsmoke); flags via SMOKE_OPTS (e.g.
# --reuse --keep-vm).  Never uses port 3333.
smoke: all
	HURDKIT_DIR="$(HURDKIT_DIR)" python3 tests/smoke.py $(SMOKE_OPTS)

install: all
ifndef DESTDIR
	$(error DESTDIR= required: / inside the VM, or a staging dir on the host)
endif
	install -d $(DESTDIR)/var/lib/subhurds/bin $(DESTDIR)/var/lib/subhurds/.slots \
	  $(DESTDIR)/hurd
	install -m 0755 $(TOOLS) $(SCRIPTS) $(DESTDIR)/var/lib/subhurds/bin/
	install -m 0755 $(BOOT) $(DESTDIR)/var/lib/subhurds/bin/boot
	install -m 0755 build/delta-seed $(DESTDIR)/var/lib/subhurds/bin/delta-seed
	install -m 0644 subhurd.boot $(DESTDIR)/var/lib/subhurds/subhurd.boot
	install -m 0755 subhurd-init $(DESTDIR)/hurd/subhurd-init

# Debian package of the same tree, for the harness to install into the
# VM.  The payload is Hurd ELF regardless of build host, so the arch
# defaults to hurd-amd64; override with DEB_ARCH= if the target's
# dpkg reports a different name (e.g. when building on the VM).
DEB_VERSION ?= 0.1
DEB_ARCH ?= hurd-amd64
DEB = build/subhurd-tools_$(DEB_VERSION)_$(DEB_ARCH).deb

deb: all
	install -d build/deb/DEBIAN build/deb/var/lib/subhurds/bin \
	  build/deb/var/lib/subhurds/.slots build/deb/hurd
	printf 'Package: subhurd-tools\nVersion: $(DEB_VERSION)\nArchitecture: $(DEB_ARCH)\nMaintainer: subhurd\nDepends: libc6, coreutils, e2fsprogs\nDescription: ephemeral and persistent GNU/Hurd subhurds on one VM\n Tools for running many subhurds on one top-level Hurd: the delta\n store class test, pid 1 wrapper, ssh gatekeeper, tcp splice helper\n and management scripts (stuff/design/).\n' > build/deb/DEBIAN/control
	install -m 0755 $(TOOLS) $(SCRIPTS) build/deb/var/lib/subhurds/bin/
	install -m 0755 $(BOOT) build/deb/var/lib/subhurds/bin/boot
	install -m 0755 build/delta-seed build/deb/var/lib/subhurds/bin/delta-seed
	install -m 0644 subhurd.boot build/deb/var/lib/subhurds/subhurd.boot
	install -m 0755 subhurd-init build/deb/hurd/subhurd-init
	dpkg-deb --build --root-owner-group build/deb $(DEB)
	@echo "=== gate: deb ==="
	dpkg-deb --info $(DEB) | sed -n '1,8p'

tests/test-init: subhurd-init.c tests/test-init.c
	$(HOSTCC) $(CFLAGS) $(HFLAGS) -o $@ tests/test-init.c

clean:
	rm -rf build $(TOOLS) tests/test-init

.PHONY: all check smoke install deb clean
