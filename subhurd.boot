#!/bin/sh
# subhurd.boot: custom boot script for subhurds (overlay
# subhurd root).
#
# The child's root is the top-level overlayfs mounted at
# $SUBHURD_OVERLAY_MNT/<NAME> (default /var/lib/subhurds/mnt/<NAME>),
# resolved by `boot --file-root` in the TOP-LEVEL namespace and handed
# to the bootstrap fs as --subhurd-root-port=${subhurd-root}.  The
# bootstrap fs is the read-only ext2 image (static subhurd-init +
# empty /servers/exec at /var/lib/subhurds/bootstrap.img) given to
# `boot` as its own -T file DEVICE; the child opens it here as
# `-T device ${root-device}` (pseudo-root), never by path.
#
# libdiskfs forwards --subhurd-root-port to pid 1 by argv (patch 0001,
# --kernel-task pattern).  subhurd-init captures the bootstrap exec
# server first, seals the overlay port, installs it as CRDIR+CWDIR,
# applies masks into the upper only, then execs /hurd/startup through
# the overlay.  --readonly is load-bearing: the bootstrap image is
# read-only, and all child writes go to the overlay upper, not to it.
#
# --boot-command consumes the remaining script-line arguments as the
# pid-1 argv (libdiskfs opts-std-startup.c); there is no
# --boot-command-line option in any Hurd tree, and an unknown option
# kills the bootstrap ext2fs.static before anything is mounted.  The
# $(task-create)/$(task-resume) tokens are consumed by the boot script
# parser and pass no arguments, so they stay last.  ${subhurd.name} /
# ${subhurd.ip} / ${subhurd.mask} / ${subhurd.gateway} are substituted
# by subhurd-boot (gateway empty = subhurd-init's /24-derived default)
# itself (sed on this template) before `boot` sees the script -- they
# are NOT boot variables.  The kernel-command-line (-c) only feeds
# /hurd/startup's own parsing; it does not reach pid 1.

/hurd/ext2fs.static --readonly --multiboot-command-line=${kernel-command-line} --host-priv-port=${host-port} --device-master-port=${device-port} --kernel-task=${kernel-task} --exec-server-task=${exec-task} --subhurd-root-port=${subhurd-root} --subhurd-overlay-port=${subhurd-overlay} -T device ${root-device} --boot-command /hurd/subhurd-init ${subhurd.name} ${subhurd.ip} ${subhurd.mask} ${subhurd.gateway} $(task-create) $(task-resume)
/hurd/exec.static $(exec-task=task-create)
