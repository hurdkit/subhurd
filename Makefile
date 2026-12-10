# subhurd: many ephemeral and persistent GNU/Hurd subhurds on one
# Debian/Hurd VM (stuff/design/ is the design; read it first).
#
# Built with the x86_64-gnu cross prefix that hurdkit's toolchain stage
# leaves in ~/opt/x86_64-gnu; the binaries run on the top-level Hurd
# inside the VM.  HURDKIT_DIR points at the local hurdkit checkout
# (override with HURDKIT_DIR=/path); HURD derives from it and points
# at its 3p/hurd tree, which is only ever read: the specialized boot
# builds out of tree (see patches/README); the live path is the
# top-level overlay root, plan §10).
#
# `make` builds and checks.  Nothing here runs on this host: running a
# subhurd needs the VM (the Phase 1/5 gates in the overlay plan).
# The patched ext2fs (patch 0001 libdiskfs) and startup (patch 0002)
# are NOT built here: they come from the hurdkit servers build tree,
# rebuilt by the `bootstrap` target (mkbootstrap.py), which also packs
# the bootstrap ext2 image (static subhurd-init + empty /servers/exec).
# Deploy ext2fs.static.patched to the guest's /hurd/ext2fs.static and
# startup.static.patched to /hurd/startup (or into a fresh upper) as
# loose artifacts, the same way overlayfs itself is deployed (plan §6).
# The delta store is retired and removed (no delta-seed, no -T
# delta, no root.delta, no patch 0001, no delta/ sources): the
# overlay upper is the only per-subhurd writable state.

PREFIX ?= $(HOME)/opt/x86_64-gnu
HURDKIT_DIR ?= $(HOME)/src/hurdkit-4
HURD ?= $(HURDKIT_DIR)/3p/hurd
HOSTCC ?= cc

# Specialized Hurd boot binary (patch 0001).  Built out of tree
# from a copy of $(HURD) with the patch applied, so the pinned
# checkout is never modified.  The result is a Hurd ELF binary that
# runs inside the VM; subhurd-boot invokes $BASE/bin/boot.  Patch
# 0001 (--file-root + libdiskfs forwarding) is the live overlay
# path; see patches/README.
BOOT_BUILD ?= $(CURDIR)/build/hurd-boot
BOOT_STAMP ?= $(BOOT_BUILD)/.boot-built
BOOT ?= $(BOOT_BUILD)/boot/boot

CC = $(PREFIX)/bin/x86_64-gnu-gcc
CFLAGS ?= -O2 -g -Wall -Wextra
HFLAGS = -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64

STOREINC = -I$(HURD)/libstore
LIBDIR = $(PREFIX)/lib
TOOLS = tcpsplice subhurd-gate subhurd-init subhurd-overlay-mount
SCRIPTS = subhurd-add subhurd-del subhurd-list subhurd-boot subhurd-diff \
	  subhurd-net-setup subhurd-teardown

# Bootstrap ext2 image (static subhurd-init + empty /servers/exec),
# built by mkbootstrap.py from the hurdkit servers build tree.  It is
# `boot`'s own -T file DEVICE; the child opens it as pseudo-root via
# -T device.  Regenerate after any subhurd-init or patch 0001/0002 change.
BOOTSTRAP_IMG ?= build/subhurd-bootstrap.img

all: $(TOOLS) boot $(BOOTSTRAP_IMG)

tcpsplice subhurd-gate: %: %.c
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $<

# subhurd-init talks to the exec server and the kernel directly
# (exec_exec/task_create for the fresh-task /hurd/startup start), so it
# links the Hurd user libraries; the host test build (test-init) is
# unaffected and compiles the same source without them.
subhurd-init: subhurd-init.c
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $< -lhurduser -lmachuser

# subhurd-overlay-mount: top-level overlayfs launcher.  It seals the
# upper store, starts /hurd/overlayfs on the mount point with fshelp,
# and records the mount in $BASE/<NAME>/pids/overlay.  It needs
# libfshelp for fshelp_start_translator_long.
subhurd-overlay-mount: subhurd-overlay-mount.c
	$(CC) $(CFLAGS) $(HFLAGS) -o $@ $< -lfshelp -lhurduser -lmachuser

$(BOOTSTRAP_IMG): mkbootstrap.py subhurd-init.c patches/0001-boot-file-root-libdiskfs.patch patches/0002-startup-overlay-auth.patch
	@mkdir -p build
	python3 mkbootstrap.py "$(HURDKIT_DIR)" "$(CURDIR)" $@

bootstrap: $(BOOTSTRAP_IMG)

# Build the specialized `boot` out of tree from a patched copy of
# $(HURD).  The pinned checkout is read-only and is only ever copied.
# The live path needs 0001 (--file-root + libdiskfs forwarding).
# The separate build dir (BOOT_BUILD) is the
# user-directed pattern from hurdkit-4 (clean configure, no stale
# generated headers from a shared tree).
boot: $(BOOT_STAMP)

$(BOOT_STAMP): $(HURD)/configure.ac patches/0001-boot-file-root-libdiskfs.patch
	rm -rf $(BOOT_BUILD)
	cp -a $(HURD) $(BOOT_BUILD)
	cd $(BOOT_BUILD) && patch -p1 < $(CURDIR)/patches/0001-boot-file-root-libdiskfs.patch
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

check: all tests/test-init
	./tests/test-init
	@for s in $(SCRIPTS); do sh -n $$s || exit 1; done
	@sh -n subhurd.boot || exit 1
	@echo "sh -n: OK"
	@file $(TOOLS) $(BOOT) | sed 's/, BuildID.*//'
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
	install -m 0755 $(TOOLS) $(SCRIPTS) $(DESTDIR)/var/lib/subhurds/bin/
	install -m 0755 $(BOOT) $(DESTDIR)/var/lib/subhurds/bin/boot
	install -m 0644 subhurd.boot $(DESTDIR)/var/lib/subhurds/subhurd.boot
	install -m 0755 subhurd-init $(DESTDIR)/hurd/subhurd-init
	install -m 0644 $(BOOTSTRAP_IMG) $(DESTDIR)/var/lib/subhurds/bootstrap.img
	# Patched servers are loose artifacts only (plan §6): deploy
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
	printf 'Package: subhurd-tools\nVersion: $(DEB_VERSION)\nArchitecture: $(DEB_ARCH)\nMaintainer: subhurd\nDepends: libc6, coreutils, e2fsprogs\nDescription: ephemeral and persistent GNU/Hurd subhurds on one VM\n Tools for running many subhurds on one top-level Hurd: the overlay\n root launcher, pid 1 wrapper, ssh gatekeeper, tcp splice helper\n and management scripts (stuff/design/).  The overlayfs translator\n itself is deployed separately as a loose artifact (plan §6).\n' > build/deb/DEBIAN/control
	install -m 0755 $(TOOLS) $(SCRIPTS) build/deb/var/lib/subhurds/bin/
	install -m 0755 $(BOOT) build/deb/var/lib/subhurds/bin/boot
	install -m 0644 subhurd.boot build/deb/var/lib/subhurds/subhurd.boot
	install -m 0755 subhurd-init build/deb/hurd/subhurd-init
	install -m 0644 $(BOOTSTRAP_IMG) build/deb/var/lib/subhurds/bootstrap.img
	dpkg-deb --build --root-owner-group build/deb $(DEB)
	@echo "=== gate: deb ==="
	dpkg-deb --info $(DEB) | sed -n '1,8p'

tests/test-init: subhurd-init.c tests/test-init.c
	$(HOSTCC) $(CFLAGS) $(HFLAGS) -o $@ tests/test-init.c

clean:
	rm -rf build $(TOOLS) tests/test-init

.PHONY: all check smoke install deb clean bootstrap
