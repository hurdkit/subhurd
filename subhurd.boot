#!/bin/sh
# subhurd.boot: custom boot script for subhurds (05-scripts.md).
#
# The default script's ext2fs line, minus --readonly and plus --writable:
# libdiskfs mounts a bootstrap filesystem read-only by default, and the
# delta store owns base writes, so ext2fs must be writable or nothing
# (not even subhurd-init's mask) reaches the delta.  --boot-command makes
# the fs exec /hurd/subhurd-init as pid 1 with NAME and IP as its
# arguments instead of /hurd/init.
# --boot-command consumes the remaining script-line arguments as the
# init command line (libdiskfs opts-std-startup.c); there is no
# --boot-command-line option in any Hurd tree, and an unknown option
# kills the bootstrap ext2fs.static before anything is mounted.  The
# $(task-create)/$(task-resume) tokens are consumed by the boot script
# parser and pass no arguments, so they stay last.  The variables come
# from subhurd-boot's -c line; the fs execs the wrapper, which applies
# the mask list and execs /hurd/init.
#
# IMPORTANT: with --boot-command set, libdiskfs builds the init argv
# ONLY from this script line (boot-start.c: argz_create of
# _diskfs_boot_command); the --multiboot-command-line (${kernel-command-line}
# above, i.e. subhurd-boot's -c line) is ignored for argv purposes.
# Extra subhurd-init arguments (currently --mask-file=) must therefore
# be substituted into this line itself -- see ${subhurd.mask}, which
# subhurd-boot replaces with "--mask-file=PATH" or "" before exec.

/hurd/ext2fs.static --writable --multiboot-command-line=${kernel-command-line} --host-priv-port=${host-port} --device-master-port=${device-port} --kernel-task=${kernel-task} --exec-server-task=${exec-task} -T device ${root-device} --boot-command /hurd/subhurd-init ${subhurd.name} ${subhurd.ip} ${subhurd.mask} $(task-create) $(task-resume)
/hurd/exec.static $(exec-task=task-create)
