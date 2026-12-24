#!/usr/bin/env python3
"""Build the subhurd bootstrap ext2 image from patched Hurd servers.

Usage: mkbootstrap.py HURDKIT_DIR SUBHURD_DIR OUT_IMG

Ensures the patch-0001 libdiskfs is in the hurdkit servers build copy
(it is a build-copy-only modification; pristine 3p is never touched),
rebuilds ext2fs.static in the hurdkit build tree, rebuilds
startup.static from the pristine source with patches/0002 applied in
the build copy (restored to pristine afterward), binary-patches the
host libexec prefix to /usr/libexec, builds a static subhurd-init,
and packs /hurd/subhurd-init plus an empty /servers/exec node into a
16MiB ext2 image with mke2fs.  Also writes the patched ext2fs and
startup next to OUT_IMG as ext2fs.static.patched / startup.static.patched
for guest deployment.
"""
import os, shutil, subprocess, sys, tempfile

def run(cmd, **kw):
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)

def apply_patch(srcroot, patch):
    """Apply PATCH under SRCROOT, failing loudly on any ambiguity.

    A dry-run failure alone cannot distinguish "already applied"
    (fine, idempotent rerun) from "patch is stale against this Hurd
    tree" (fatal: the image would ship without the feature).  Check
    the reverse dry-run: already-applied must reverse cleanly;
    anything else is a hard error naming the patch."""
    r = subprocess.run(["patch", "-p1", "--dry-run", "-i", patch],
                       cwd=srcroot, capture_output=True, text=True)
    if r.returncode == 0:
        subprocess.run(["patch", "-p1", "-i", patch], cwd=srcroot,
                       check=True, capture_output=True)
        return True
    rev = subprocess.run(["patch", "-p1", "-R", "--dry-run", "-i", patch],
                         cwd=srcroot, capture_output=True, text=True)
    if rev.returncode == 0:
        return False  # already applied (verified by clean reverse)
    print(f"error: patch {patch} neither applies nor reverses cleanly "
          f"under {srcroot}; the Hurd tree moved — refresh the patch",
          file=sys.stderr)
    print("forward dry-run:\n" + r.stdout + r.stderr, file=sys.stderr)
    print("reverse dry-run:\n" + rev.stdout + rev.stderr, file=sys.stderr)
    sys.exit(1)

def main():
    if len(sys.argv) != 4:
        print("usage: mkbootstrap.py HURDKIT_DIR SUBHURD_DIR OUT_IMG", file=sys.stderr)
        return 2
    hurdkit, subhurd, out = sys.argv[1:4]
    prefix_bin = os.path.expanduser("~/opt/x86_64-gnu/bin")
    cc = os.path.join(prefix_bin, "x86_64-gnu-gcc")
    env = dict(os.environ, PATH=prefix_bin + ":" + os.environ.get("PATH", ""))

    src = os.path.join(hurdkit, "build/hurd-servers-src")
    bld = os.path.join(hurdkit, "build/hurd-servers")
    pristine3p = os.path.join(hurdkit, "3p/hurd")

    # Reset the files both patches touch from pristine 3p first, so
    # a previous interrupted run (SIGKILL mid-patch, which skips
    # finally-restore) cannot leave subhurd state in the shared
    # build copy for unrelated hurdkit builds to pick up.
    for rel in ("boot/boot.c",
                "libdiskfs/boot-start.c",
                "libdiskfs/opts-std-startup.c",
                "startup/startup.c"):
        shutil.copyfile(os.path.join(pristine3p, rel),
                        os.path.join(src, rel))
    print("reset patched files from pristine 3p")

    # Patch 0001 libdiskfs in the build copy (idempotent, verified;
    # pristine 3p is never written).
    p2 = os.path.join(subhurd, "patches/0001-boot-file-root-libdiskfs.patch")
    if apply_patch(src, p2):
        print("applied patch 0001 to build libdiskfs")
    else:
        print("patch 0001 already present in build libdiskfs (verified)")
    run(["make", "-C", os.path.join(bld, "libdiskfs"), "-j4"], env=env)
    ext2 = os.path.join(bld, "ext2fs/ext2fs.static")
    if os.path.exists(ext2):
        os.remove(ext2)
    run(["make", "-C", os.path.join(bld, "ext2fs"), "ext2fs.static", "-j4"], env=env)

    # Patch 0002 startup in the build copy; restore pristine after.
    # (supersedes the retired skip-reauth stopgap: stock
    # reauth now works via the overlay relay.)
    st_src = os.path.join(src, "startup/startup.c")
    pristine = open(st_src, "rb").read()
    st = os.path.join(bld, "startup/startup.static")
    try:
        subprocess.run(["patch", "-p1", "-i",
                        os.path.join(subhurd, "patches/0002-startup-overlay-auth.patch")],
                       cwd=src, check=True, capture_output=True)
        if os.path.exists(st):
            os.remove(st)
        run(["make", "-C", os.path.join(bld, "startup"), "startup.static", "-j4"], env=env)
    finally:
        open(st_src, "wb").write(pristine)

    # The hurdkit build bakes the host prefix into LIBEXECDIR strings;
    # the guest's /usr/libexec is the real location.  Shorter zero-
    # padded replacement (same-length rewrite keeps offsets valid).
    # Skip a pair whose old string is absent: that hurdkit was
    # configured with --libexecdir=/usr/libexec already.
    data = bytearray(open(st, "rb").read())
    for old, new in ((b"/home/chz/opt/x86_64-gnu/libexec/console-run", b"/usr/libexec/console-run"),
                     (b"/home/chz/opt/x86_64-gnu/libexec/runsystem", b"/usr/libexec/runsystem")):
        i = data.find(old)
        if i < 0:
            continue
        data[i:i+len(old)] = new + b"\x00" * (len(old) - len(new))
    tmpdir = tempfile.mkdtemp(prefix="subhurd-bootstrap-")
    fixed_startup = os.path.join(tmpdir, "startup.static")
    open(fixed_startup, "wb").write(data)
    os.chmod(fixed_startup, 0o755)

    # Static subhurd-init (the bootstrap root has no shared libraries).
    init_static = os.path.join(tmpdir, "subhurd-init.static")
    run([cc, "-O2", "-g", "-Wall", "-Wextra", "-D_GNU_SOURCE", "-D_FILE_OFFSET_BITS=64",
         "-I", os.path.join(subhurd, "gen"),
         "-static", "-o", init_static,
         os.path.join(subhurd, "src", "subhurd-init.c"),
         os.path.join(subhurd, "src", "md5.c"),
         os.path.join(subhurd, "src", "hooks.c"),
         os.path.join(subhurd, "src", "masks.c"),
         "-Wl,--start-group", "-lhurduser", "-lmachuser", "-lpthread", "-Wl,--end-group"])

    rootdir = os.path.join(tmpdir, "root")
    os.makedirs(os.path.join(rootdir, "hurd"), exist_ok=True)
    os.makedirs(os.path.join(rootdir, "servers"), exist_ok=True)
    shutil.copyfile(init_static, os.path.join(rootdir, "hurd/subhurd-init"))
    os.chmod(os.path.join(rootdir, "hurd/subhurd-init"), 0o755)
    open(os.path.join(rootdir, "servers/exec"), "wb").close()

    run(["mke2fs", "-q", "-t", "ext2", "-d", rootdir, "-b", "4096", out, "16M"])

    # Side-copies for guest deployment (patched ext2fs / startup).
    outdir = os.path.dirname(os.path.abspath(out))
    shutil.copyfile(ext2, os.path.join(outdir, "ext2fs.static.patched"))
    shutil.copyfile(fixed_startup, os.path.join(outdir, "startup.static.patched"))
    os.chmod(os.path.join(outdir, "ext2fs.static.patched"), 0o755)
    os.chmod(os.path.join(outdir, "startup.static.patched"), 0o755)
    print(f"bootstrap image: {out}")
    print(f"patched ext2fs: {ext2} (-> {outdir}/ext2fs.static.patched)")
    print(f"patched startup: {fixed_startup} (-> {outdir}/startup.static.patched)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
