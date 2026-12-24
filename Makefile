# subhurd: many ephemeral and persistent GNU/Hurd subhurds on one
# Debian/Hurd VM.
#
# Built with the x86_64-gnu cross prefix that hurdkit's toolchain stage
# leaves in ~/opt/x86_64-gnu; the binaries run on the top-level Hurd
# inside the VM.  HURDKIT_DIR points at the local hurdkit checkout
# (override with HURDKIT_DIR=/path); HURD derives from it and points
# at its 3p/hurd tree, which is only ever read: the specialized boot
# builds out of tree (see patches/README); the live path is the
# top-level overlay root).
#
# `make` builds and checks.  Nothing here runs on this host: running a
# subhurd needs the VM (see `make smoke`).
# The patched ext2fs (patch 0001 libdiskfs) and startup (patch 0002)
# are NOT built here: they come from the hurdkit servers build tree,
# rebuilt by the `bootstrap` target (mkbootstrap.py), which also packs
# the bootstrap ext2 image (static subhurd-init + empty /servers/exec).
# Deploy ext2fs.static.patched to the guest's /hurd/ext2fs.static and
# startup.static.patched to /hurd/startup (or into a fresh upper) as
# loose artifacts, the same way overlayfs itself is deployed.
# The delta store is retired and removed (no delta-seed, no -T
# delta, no root.delta, no patch 0001, no delta/ sources): the
# overlay upper is the only per-subhurd writable state.

PREFIX ?= $(HOME)/opt/x86_64-gnu
HURDKIT_DIR ?= $(HOME)/src/hurdkit-4
HURD ?= $(HURDKIT_DIR)/3p/hurd
HOSTCC ?= cc

# Specialized Hurd boot binary (patches 0001 + 0003 + 0004).  Built
# out of tree from a copy of $(HURD) with the patches applied, so
# the pinned checkout is never modified.  The result is a Hurd ELF
# binary that runs inside the VM; subhurd-boot invokes $BASE/bin/boot.
# Patch 0001 (--file-root + libdiskfs forwarding) is the live overlay
# path; patch 0003 (namespace-port handoff, env-optional) lets
# subhurd-top sample without ssh; patch 0004 forwards
# interrupt_operation through the namespace forwarder so the outer
# proc's relay watchdog can cancel wedged inner RPCs; see
# patches/README.
BOOT_BUILD ?= $(CURDIR)/build/hurd-boot
BOOT_STAMP ?= $(BOOT_BUILD)/.boot-built
BOOT ?= $(BOOT_BUILD)/boot/boot

CC = $(PREFIX)/bin/x86_64-gnu-gcc
CFLAGS ?= -O2 -g -Wall -Wextra
HFLAGS = -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64

STOREINC = -I$(HURD)/libstore
LIBDIR = $(PREFIX)/lib
TOOLS = tcpsplice subhurd-gate subhurd-init subhurd-overlay-mount subhurd-proc-list
TOOL_BINS = $(addprefix build/,$(TOOLS))
SCRIPTS = subhurd-add subhurd-del subhurd-list subhurd-boot subhurd-diff \
	  subhurd-export subhurd-apply \
	  subhurd-net-setup subhurd-teardown subhurd-stop subhurd-start \
	  subhurd-restart subhurd-status subhurd-top subhurd-logs subhurd-console \
	  subhurd-snapshot subhurd-clone subhurd-rename subhurd-config \
	  subhurd-gc subhurd-claim-slot
GEN_HDR = gen/run_hook.h
TEST_BINS = build/tests/test-init build/tests/test-init-helpers build/tests/test-gate

# Bootstrap ext2 image (static subhurd-init + empty /servers/exec),
# built by mkbootstrap.py from the hurdkit servers build tree.  It is
# `boot`'s own -T file DEVICE; the child opens it as pseudo-root via
# -T device.  Regenerate after any subhurd-init or patch 0001/0002 change.
BOOTSTRAP_IMG ?= build/subhurd-bootstrap.img

# Module objects for the two multi-file tools.  subhurd-init splits
# into main + md5/hooks/masks; subhurd-gate into main + gate-util/
# gate-boot (shared config in gate-config.h).  The generic build/%
# rule below covers the single-file tools (tcpsplice); the two
# multi-file tools and overlay-mount get explicit rules.
INIT_OBJS = build/subhurd-init.o build/md5.o build/hooks.o build/masks.o
GATE_OBJS = build/subhurd-gate.o build/gate-util.o build/gate-boot.o
INIT_SRCS = src/subhurd-init.c src/md5.c src/hooks.c src/masks.c
INIT_HDRS = src/hooks.h src/masks.h src/md5.h
GATE_SRCS = src/subhurd-gate.c src/gate-util.c src/gate-boot.c
GATE_HDRS = src/gate-util.h src/gate-boot.h src/gate-config.h

all: $(TOOL_BINS) boot $(BOOTSTRAP_IMG)

build/%: src/%.c | build
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $<

# Object rules carry -I gen so hooks.c finds the generated run_hook.h;
# the include is harmless for the other modules.
build/%.o: src/%.c $(INIT_HDRS) $(GATE_HDRS) $(GEN_HDR) | build
	$(CC) $(CFLAGS) $(HFLAGS) -I gen -c -o $@ $<

build/subhurd-overlay-mount: src/subhurd-overlay-mount.c | build
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $< -lfshelp -lhurduser -lmachuser

build/subhurd-proc-list: src/subhurd-proc-list.c | build
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $< -lps -lihash -lshouldbeinlibc -lhurduser -lmachuser

# subhurd-init talks to the exec server and the kernel directly
# (exec_exec/task_create for the fresh-task /hurd/startup start), so it
# links the Hurd user libraries; the host test build (test-init) is
# unaffected and compiles the same source without them.
# Runsystem hook embedded by subhurd-init: regenerate the C header
# whenever the shell source changes (xxd is host tooling; the guest
# only ever sees the compiled string).  `sh -n` lints the shell at
# build time so a quoting slip fails the host build, not a boot.
$(GEN_HDR): lib/runsystem.sh gen_run_hook.py | gen
	sh -n lib/runsystem.sh
	python3 gen_run_hook.py lib/runsystem.sh $@

build/subhurd-init: $(INIT_OBJS) | build
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $(INIT_OBJS) -lhurduser -lmachuser

build/subhurd-gate: $(GATE_OBJS) | build
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $(GATE_OBJS)

# (subhurd-overlay-mount rule is above with the other tools.)

$(BOOTSTRAP_IMG): mkbootstrap.py $(INIT_SRCS) $(INIT_HDRS) lib/runsystem.sh patches/0001-boot-file-root-libdiskfs.patch patches/0002-startup-overlay-auth.patch $(GEN_HDR)
	@mkdir -p build
	python3 mkbootstrap.py "$(HURDKIT_DIR)" "$(CURDIR)" $@

bootstrap: $(BOOTSTRAP_IMG)

# Build the specialized `boot` out of tree from a patched copy of
# $(HURD).  The pinned checkout is read-only and is only ever copied.
# The live path needs 0001 (--file-root + libdiskfs forwarding),
# 0003 (namespace-port handoff for subhurd-top), and 0004 (forward
# interrupt_operation for the proc relay watchdog).
# The separate build dir (BOOT_BUILD) is the
# user-directed pattern from hurdkit-4 (clean configure, no stale
# generated headers from a shared tree).
boot: $(BOOT_STAMP)

$(BOOT_STAMP): $(HURD)/configure.ac patches/0001-boot-file-root-libdiskfs.patch patches/0003-boot-proc-ns-handoff.patch patches/0004-boot-forward-interrupt.patch
	rm -rf $(BOOT_BUILD)
	cp -a $(HURD) $(BOOT_BUILD)
	cd $(BOOT_BUILD) && patch -p1 < $(CURDIR)/patches/0001-boot-file-root-libdiskfs.patch
	cd $(BOOT_BUILD) && patch -p1 < $(CURDIR)/patches/0003-boot-proc-ns-handoff.patch
	cd $(BOOT_BUILD) && patch -p1 < $(CURDIR)/patches/0004-boot-forward-interrupt.patch
	cd $(BOOT_BUILD) && autoreconf -i
	cd $(BOOT_BUILD) && PATH="$(PREFIX)/bin:$$PATH" ./configure \
	  --host=x86_64-gnu --build="$$(./config.guess)" \
	  CC="$(PREFIX)/bin/x86_64-gnu-gcc" --without-parted
	cd $(BOOT_BUILD) && PATH="$(PREFIX)/bin:$$PATH" $(MAKE) boot \
	  LDLIBS="-lpthread -lhurduser -lmachuser"
	# Re-link boot with --whole-archive libstore.a so every libstore
	# class (registered via the store_std_classes ELF section) is
	# embedded in the executable itself.  Otherwise boot dynamically
	# resolves libstore.so at runtime on the VM, which lacks those
	# classes.
	cd $(BOOT_BUILD)/boot && PATH="$(PREFIX)/bin:$$PATH" $(CC) $(CFLAGS) -std=gnu99 -uargp_program_bug_address -o boot \
	  boot.o notifyServer.o deviceServer.o ioServer.o io_replyUser.o device_replyUser.o \
	  termServer.o boot_script.o userland-boot.o machServer.o mach_hostServer.o \
	  gnumachServer.o task_notifyServer.o \
	  -Wl,--whole-archive ../libstore/libstore.a -Wl,--no-whole-archive \
	  ../libhurdbugaddr/libhurdbugaddr.a ../libshouldbeinlibc/libshouldbeinlibc.a \
	  ../libihash/libihash.a -lpthread -lhurduser -lmachuser
	touch $@

check: all $(TEST_BINS)
	./build/tests/test-init
	./build/tests/test-init-helpers
	./build/tests/test-gate
	@for s in $(SCRIPTS); do sh -n tools/$$s || exit 1; done
	@sh -n lib/subhurd.boot || exit 1
	@sh -n lib/subhurd-lib.sh || exit 1
	@echo "sh -n: OK"
	bash tests/test-shell.sh
	@file $(TOOL_BINS) $(BOOT) | sed 's/, BuildID.*//'
	@echo "Hurd ELF only; the run gates (tests, boot, ssh) need the VM"

# Full-stack smoke test on a throwaway hurdkit-4 VM overlay: deploy
# (deb payload + loose overlayfs/ext2fs/startup/bootstrap artifacts),
# net-setup --apply, two persistent subhurds, gate cold-boot login,
# hostfwd login, teardown.  Env: SMOKE_SSH_PORT (default 5657),
# SMOKE_NAME (default subhurdsmoke), SMOKE_FWD_PORT (default 2201;
# never 3333); flags via SMOKE_OPTS (e.g. --reuse --keep-vm --no-deb).
#
# This is the overlay integration gate (§12 phase 5 of
# top_level_overlayfs_plan.md): it boots children through the sealed
# top-level overlay root, so a pass proves the §10 migration and a
# failure is a real overlay-path failure, not a delta-path artifact.
smoke: all
	HURDKIT_DIR="$(HURDKIT_DIR)" python3 tests/smoke.py $(SMOKE_OPTS)

install: all
ifndef DESTDIR
	$(error DESTDIR= required: / inside the VM, or a staging dir on the host)
endif
	install -d $(DESTDIR)/var/lib/subhurds/bin $(DESTDIR)/var/lib/subhurds/.slots \
	  $(DESTDIR)/var/lib/subhurds/mnt $(DESTDIR)/hurd
	install -m 0755 $(TOOL_BINS) $(addprefix tools/,$(SCRIPTS)) $(DESTDIR)/var/lib/subhurds/bin/
	install -m 0755 lib/subhurd-lib.sh $(DESTDIR)/var/lib/subhurds/bin/
	install -m 0755 $(BOOT) $(DESTDIR)/var/lib/subhurds/bin/boot
	install -m 0644 lib/subhurd.boot $(DESTDIR)/var/lib/subhurds/subhurd.boot
	install -m 0755 build/subhurd-init $(DESTDIR)/hurd/subhurd-init
	install -m 0644 $(BOOTSTRAP_IMG) $(DESTDIR)/var/lib/subhurds/bootstrap.img
	# Patched servers are loose artifacts only: deploy
	# build/ext2fs.static.patched -> /hurd/ext2fs.static and
	# build/startup.static.patched -> /hurd/startup (or into a fresh
	# upper) separately; the deb/install tree never overwrites them.

# Debian package of the same tree, for the harness to install into the
# VM.  The payload is Hurd ELF regardless of build host, so the arch
# defaults to hurd-amd64; override with DEB_ARCH= if the target's
# dpkg reports a different name (e.g. when building on the VM).
DEB_VERSION ?= 0.1
DEB_ARCH ?= hurd-amd64
DEB = build/subhurd-tools_$(DEB_VERSION)_$(DEB_ARCH).deb

deb: all
	rm -rf build/deb
	install -d build/deb/DEBIAN build/deb/var/lib/subhurds/bin \
	  build/deb/var/lib/subhurds/.slots build/deb/var/lib/subhurds/mnt build/deb/hurd
	printf 'Package: subhurd-tools\nVersion: $(DEB_VERSION)\nArchitecture: $(DEB_ARCH)\nMaintainer: subhurd\nDepends: libc6, coreutils, e2fsprogs\nDescription: ephemeral and persistent GNU/Hurd subhurds on one VM\n Tools for running many subhurds on one top-level Hurd: the overlay\n root launcher, pid 1 wrapper, ssh gatekeeper, tcp splice helper\n and management scripts.  The overlayfs translator\n itself is deployed separately as a loose artifact.\n' > build/deb/DEBIAN/control
	install -m 0755 $(TOOL_BINS) $(addprefix tools/,$(SCRIPTS)) build/deb/var/lib/subhurds/bin/
	install -m 0755 lib/subhurd-lib.sh build/deb/var/lib/subhurds/bin/
	install -m 0755 $(BOOT) build/deb/var/lib/subhurds/bin/boot
	install -m 0644 lib/subhurd.boot build/deb/var/lib/subhurds/subhurd.boot
	install -m 0755 build/subhurd-init build/deb/hurd/subhurd-init
	install -m 0644 $(BOOTSTRAP_IMG) build/deb/var/lib/subhurds/bootstrap.img
	dpkg-deb --build --root-owner-group build/deb $(DEB)
	@echo "=== gate: deb ==="
	dpkg-deb --info $(DEB) | sed -n '1,8p'

# Host tests compile the production modules with HOSTCC directly
# (the build/%.o objects above are cross objects and cannot link here).
build/tests/test-init: tests/test-init.c src/md5.c src/hooks.c src/masks.c $(INIT_HDRS) $(GEN_HDR) | build/tests
	$(HOSTCC) $(CFLAGS) $(HFLAGS) -I gen -o $@ tests/test-init.c src/md5.c src/hooks.c src/masks.c

build/tests/test-init-helpers: tests/test-init-helpers.c src/md5.c src/hooks.c src/masks.c $(INIT_HDRS) $(GEN_HDR) | build/tests
	$(HOSTCC) $(CFLAGS) $(HFLAGS) -I gen -o $@ tests/test-init-helpers.c src/md5.c src/hooks.c src/masks.c

build/tests/test-gate: tests/test-gate.c src/gate-util.c src/gate-boot.c $(GATE_HDRS) | build/tests
	$(HOSTCC) $(CFLAGS) $(HFLAGS) -o $@ tests/test-gate.c src/gate-util.c src/gate-boot.c

build build/tests gen:
	mkdir -p $@

clean:
	rm -rf build

.PHONY: all check smoke install deb clean bootstrap
