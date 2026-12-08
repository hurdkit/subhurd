#!/usr/bin/env python3
"""Host-side smoke test: fresh hurdkit-4 VM, full subhurd bring-up.

Starts a throwaway overlay VM (NAME=subhurdsmoke), deploys the built
tools, runs `subhurd-net-setup --apply`, boots two persistent
subhurds (slots 1-2), verifies SSH login into each plus a cold-boot
`subhurd-gate` login and the QEMU HOSTFWDS forward from the host,
then deletes the subhurds and quits the VM.  Exits nonzero on the
first failed check; cleanup (del + monitor quit) runs on every path.

Usage:
    make smoke                      # uses HURDKIT_DIR, default port 5657
    python3 tests/smoke.py [--reuse] [--keep-vm] [--port N]

Env overrides: HURDKIT_DIR, SMOKE_SSH_PORT, SMOKE_NAME,
SMOKE_FWD_PORT (host port forwarded to guest 2201; default 2201 --
pick another if a concurrent VM already forwards 2201, e.g. SMOKE_FWD_PORT=2211
when subhurdtest on 5656 is running).
Never touches port 3333 (standing instruction) or any other VM.
"""

import argparse
import os
import shutil
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HURDKIT_DIR = os.environ.get("HURDKIT_DIR", os.path.expanduser("~/src/hurdkit-4"))
# hurdkit-4 switched guest keys to ECDSA P-384; prefer the new
# key, fall back to the Ed25519 one for older images still paired
# with it (existing guests accept both after provisioning appends).
SSH_KEY = os.path.join(HURDKIT_DIR, "img/keys/root_p384")
if not os.path.exists(SSH_KEY):
    SSH_KEY = os.path.join(HURDKIT_DIR, "img/keys/root_ed25519")
VM_SCRIPT = os.path.join(HURDKIT_DIR, "scripts/hurd_vm.sh")
NAME = os.environ.get("SMOKE_NAME", "subhurdsmoke")
SSH_PORT = int(os.environ.get("SMOKE_SSH_PORT", "5657"))
FWD_PORT = int(os.environ.get("SMOKE_FWD_PORT", "2201"))
GATE_PORT = 3399  # guest-local gate listen port (inside the guest)
BASE = "/var/lib/subhurds"

SSH_OPTS = [
    "-o", "StrictHostKeyChecking=no",
    "-o", "UserKnownHostsFile=/dev/null",
    "-o", "ConnectTimeout=10",
]


class Fail(Exception):
    pass


def run(cmd, timeout=60, check=True, capture=True, env=None):
    kw = {"timeout": timeout}
    if env is not None:
        kw["env"] = env
    if capture:
        kw.update(text=True, capture_output=True)
    r = subprocess.run(cmd, **kw)
    if check and r.returncode != 0:
        raise Fail(f"{' '.join(map(str, cmd[:3]))}... rc={r.returncode}\n"
                   f"{(r.stdout or '')[-2000:]}\n{(r.stderr or '')[-2000:]}")
    return r


def guest_ssh(remote, timeout=120, check=True, port=None):
    """Run REMOTE on the top-level guest; return stdout.

    With check=False, return (stdout, stderr, rc) instead of raising
    (for polling across the SSH-dropping re-point)."""
    r = run(["ssh", "-i", SSH_KEY, "-p", str(port or SSH_PORT), *SSH_OPTS,
             "root@127.0.0.1", remote], timeout=timeout, check=False)
    if not check:
        return (r.stdout or "", r.stderr or "", r.returncode)
    if r.returncode != 0:
        raise Fail(f"guest rc={r.returncode}: {remote[:80]}\n"
                   f"{(r.stdout or '')[-2000:]}\n{(r.stderr or '')[-2000:]}")
    return r.stdout or ""


def guest_try(remote, timeout=30):
    return guest_ssh(remote, timeout=timeout)


def host_banner(port, timeout=10):
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        s.settimeout(timeout)
        return s.recv(64).decode("utf-8", "replace")


def host_login(port, expected_host):
    out = run(["ssh", "-p", str(port), "-i", SSH_KEY, *SSH_OPTS,
               "root@127.0.0.1", "hostname; id -u"], timeout=60).stdout
    lines = [l for l in out.splitlines() if l.strip()]
    if lines[:2] != [expected_host, "0"]:
        raise Fail(f"login on :{port}: got {lines!r}, want [{expected_host!r}, '0']")


def monitor_quit(sock_path):
    try:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(3)
        s.connect(sock_path)
        time.sleep(0.3)
        try:
            s.recv(4096)
        except socket.timeout:
            pass
        s.sendall(b"quit\n")
        time.sleep(1)
        s.close()
    except OSError:
        pass


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--reuse", action="store_true",
                    help="reuse existing overlay instead of recreating it")
    ap.add_argument("--keep-vm", action="store_true",
                    help="leave the VM running on failure/success")
    ap.add_argument("--port", type=int, default=SSH_PORT,
                    help="guest SSH forward port (default %(default)s)")
    args = ap.parse_args()
    port = args.port

    for p in (SSH_KEY, VM_SCRIPT):
        if not os.path.exists(p):
            raise Fail(f"missing {p} (set HURDKIT_DIR?)")
    for p in ("tcpsplice", "subhurd-gate", "subhurd-init", "build/delta-seed",
              "build/hurd-boot/boot/boot"):
        if not os.path.exists(os.path.join(ROOT, p)):
            raise Fail(f"missing build artifact {p}; run `make` first")

    tmpdir = os.path.join(HURDKIT_DIR, "img/tmp")
    monitor_sock = os.path.join(tmpdir, f"{NAME}-monitor.sock")
    steps = []

    def step(msg):
        steps.append(msg)
        print(f"[{len(steps)}] {msg}", flush=True)

    try:
        step(f"launch VM NAME={NAME} SSH :{port} HOSTFWDS={FWD_PORT}:2201"
             + (" (reuse overlay)" if args.reuse else " (fresh overlay)"))
        env = dict(os.environ, NAME=NAME, SSH_PORT=str(port),
                   HOSTFWDS=f"{FWD_PORT}:2201", DAEMONIZE="1", WAIT_SSH="120s")
        if args.reuse:
            env["REUSE"] = "1"
        run(["bash", VM_SCRIPT, "virtio"], timeout=300, env=env)

        step("deploy tools")
        guest_try(f"mkdir -p {BASE}/bin {BASE}/.slots")
        files = ["subhurd-add", "subhurd-del", "subhurd-list", "subhurd-boot",
                 "subhurd-diff", "subhurd-net-setup", "tcpsplice",
                 "subhurd-gate", "build/delta-seed", "build/hurd-boot/boot/boot"]
        # boot's staged name collides with the subhurd-boot script name
        # on copy; deploy it under its final name via a temp rename.
        guest_try(f"rm -f {BASE}/bin/boot {BASE}/bin/delta-seed")
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
             *[os.path.join(ROOT, f) for f in files if f != "build/hurd-boot/boot/boot"],
             f"root@127.0.0.1:{BASE}/bin/"], timeout=120)
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
             os.path.join(ROOT, "build/hurd-boot/boot/boot"),
             f"root@127.0.0.1:{BASE}/bin/boot.real"], timeout=120)
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
             os.path.join(ROOT, "build/delta-seed"),
             f"root@127.0.0.1:{BASE}/bin/delta-seed"], timeout=120)
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
             os.path.join(ROOT, "subhurd.boot"),
             f"root@127.0.0.1:{BASE}/subhurd.boot"], timeout=60)
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
             os.path.join(ROOT, "subhurd-init"),
             "root@127.0.0.1:/hurd/subhurd-init"], timeout=60)
        guest_try(f"mv {BASE}/bin/boot.real {BASE}/bin/boot; "
                  f"chmod 0755 /hurd/subhurd-init {BASE}/bin/*; sync")
        mux = guest_try("md5sum /hurd/eth-multiplexer").strip()
        step(f"mux in image: {mux}")

        step("subhurd-net-setup --apply (detached; drops SSH)")
        guest_try("rm -f /tmp/apply.done; nohup sh -c "
                  f"'{BASE}/bin/subhurd-net-setup --apply > /tmp/apply.log 2>&1; "
                  "echo DONE:$? >> /tmp/apply.log; touch /tmp/apply.done' "
                  ">/dev/null 2>&1 &")
        deadline = time.time() + 180
        applied = ""
        while time.time() < deadline:
            time.sleep(3)
            out, _err, _rc = guest_ssh(
                "cat /tmp/apply.log 2>/dev/null; "
                "test -f /tmp/apply.done && echo APPLIED", timeout=20, check=False)
            if out:
                applied = out
            if "APPLIED" in applied:
                break
        if "GATEWAY_OK" not in applied:
            raise Fail(f"--apply did not reach GATEWAY_OK:\n{applied[-2000:]}")
        step("pfinet re-pointed, gateway OK")

        step("boot demo (slot 1) and demo2 (slot 2)")
        guest_try("rm -f /tmp/add1.done /tmp/add2.done; nohup sh -c "
                  f"'{BASE}/bin/subhurd-add demo; echo ADD1:$? > /tmp/add1.done; "
                  f"{BASE}/bin/subhurd-add demo2; echo ADD2:$? > /tmp/add2.done' "
                  ">/tmp/addboth.log 2>&1 &")
        deadline = time.time() + 240
        done = ""
        while time.time() < deadline:
            time.sleep(5)
            out, _e, _r = guest_ssh(
                "cat /tmp/add1.done /tmp/add2.done 2>/dev/null; "
                "cat /tmp/addboth.log 2>/dev/null", timeout=20, check=False)
            if out:
                done = out
            # demo done when ADD1 appears (with any rc), demo2 when
            # ADD2 appears; success requires both rc=0.  Guest /tmp
            # is volatile across resets, so a missing ADD2 with a
            # live addboth.log tail is still progress -- keep
            # polling until BOTH markers appear or the deadline.
            if done.count("ADD1:") >= 1 and done.count("ADD2:") >= 1:
                break
        if "ADD1:0" not in done or "ADD2:0" not in done:
            raise Fail(f"subhurd-add failed:\n{done[-2000:]}")
        listing = guest_try(f"{BASE}/bin/subhurd-list")
        step("subhurd-list:\n" + "\n".join("    " + l for l in listing.splitlines()))

        step("login into each subhurd from the guest")
        guest_try(f"scp -i {SSH_KEY} {SSH_KEY} /tmp/hkey2 2>/dev/null || true")
        # host key for guest->subhurd: copy harness key via scp from host
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
             "root@127.0.0.1:/tmp/hkey2"], timeout=60)
        for name, ip in (("demo", "10.0.2.11"), ("demo2", "10.0.2.12")):
            out = guest_try(
                f"chmod 0600 /tmp/hkey2; KN=/tmp/kh.$$; "
                f"timeout 20 ssh -i /tmp/hkey2 -o StrictHostKeyChecking=no "
                f"-o UserKnownHostsFile=$KN -o ConnectTimeout=8 root@{ip} "
                f"'hostname; id -u' 2>&1; rm -f $KN")
            lines = [l for l in out.splitlines()
                     if l.strip() and not l.startswith("Warning:")]
            if lines[:2] != [name, "0"]:
                raise Fail(f"{name} login: got {lines!r}, want [{name!r}, '0']")
            step(f"  {name} ({ip}) login OK")
        guest_try("rm -f /tmp/hkey2")

        step(f"host login via HOSTFWDS {FWD_PORT}:2201 (slot-1 splice)")
        banner = host_banner(FWD_PORT)
        if not banner.startswith("SSH-"):
            raise Fail(f"{FWD_PORT} banner: {banner!r}")
        host_login(FWD_PORT, "demo")
        step("  host->demo login OK")

        # Extra-mask coverage: demo was booted without masks, but a
        # fresh persistent subhurd with --mask-file must see the
        # masked file truncated while the top level keeps its
        # bytes.  The masked path must exist in the base image
        # (subhurd /tmp is a fresh overlay, so a top-level-only
        # sentinel would simply be absent inside).  Use an
        # image file with known non-zero size: record its size
        # top-level first, mask it, expect 0 inside + same outside.
        step("masked subhurd (slot 3, image file truncated inside only)")
        guest_try(f"wc -c < /etc/motd > /tmp/motd.before; "
                  f"printf '/etc/motd\\n' > /tmp/masks.txt; "
                  f"rm -f /tmp/add3.done; nohup sh -c "
                  f"'{BASE}/bin/subhurd-add masked --mask-file=/tmp/masks.txt; "
                  f"echo ADD3:$? > /tmp/add3.done' >/tmp/add3.log 2>&1 &")
        deadline = time.time() + 180
        done3 = ""
        while time.time() < deadline:
            time.sleep(5)
            out, _e, _r = guest_ssh(
                "cat /tmp/add3.done 2>/dev/null; cat /tmp/add3.log 2>/dev/null",
                timeout=20, check=False)
            if out:
                done3 = out
            if "ADD3:" in done3:
                break
        if "ADD3:0" not in done3:
            raise Fail(f"masked subhurd-add failed:\n{done3[-2000:]}")
        # Harness key is still in /tmp/hkey2 from the scp above?  It was
        # installed for guest->subhurd logins; re-install defensively.
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
             "root@127.0.0.1:/tmp/hkey2"], timeout=60)
        out = guest_try(
            f"chmod 0600 /tmp/hkey2; KN=/tmp/kh.$$; "
            f"timeout 20 ssh -i /tmp/hkey2 -o StrictHostKeyChecking=no "
            f"-o UserKnownHostsFile=$KN -o ConnectTimeout=8 root@10.0.2.13 "
            f"'hostname; wc -c < /etc/motd' 2>&1; rm -f $KN")
        mlines = [l for l in out.splitlines()
                  if l.strip() and not l.startswith("Warning:")]
        if mlines[:1] != ["masked"]:
            raise Fail(f"masked login identity wrong: {mlines!r}")
        try:
            inside = int(mlines[1].strip())
        except (IndexError, ValueError):
            raise Fail(f"masked file size unparsable: {mlines!r}")
        if inside != 0:
            raise Fail(f"masked file not truncated: {inside} bytes")
        before = guest_try("cat /tmp/motd.before; wc -c < /etc/motd").split()
        if len(before) < 2 or before[0] != before[1] or int(before[0]) == 0:
            raise Fail(f"top-level masked file altered: {before!r}")
        step(f"  masked file OK (0 inside, {before[0]} bytes intact top-level)")

        # Soak: two more persistent subhurds concurrently (slots 4+6;
        # slot 5 is reserved: 10.0.2.15 is the top-level guest IP and
        # a subhurd there is unreachable -- allocation skips it).
        # 5 persistent total incl. masked.  Verifies slot/IP/port
        # allocation under concurrency and that earlier logins still
        # work after later boots (mux fabric isolation).
        step("soak: boot soak1/soak2 concurrently (slots 4,6)")
        guest_try("rm -f /tmp/add45.done; nohup sh -c "
                  f"'{BASE}/bin/subhurd-add soak1 & {BASE}/bin/subhurd-add soak2 & "
                  "wait; echo ADD45:done > /tmp/add45.done' "
                  ">/tmp/add45.log 2>&1 &")
        deadline = time.time() + 300
        done45 = ""
        while time.time() < deadline:
            time.sleep(5)
            out, _e, _r = guest_ssh(
                "cat /tmp/add45.done /tmp/add45.log 2>/dev/null; "
                f"{BASE}/bin/subhurd-list 2>/dev/null",
                timeout=20, check=False)
            if out:
                done45 = out
            if "ADD45:done" in done45 and "soak1" in done45 and "soak2" in done45:
                break
        if "ADD45:done" not in done45:
            raise Fail(f"soak boot failed:\n{done45[-2000:]}")
        listing = guest_try(f"{BASE}/bin/subhurd-list")
        step("subhurd-list after soak:\n" + "\n".join("    " + l for l in listing.splitlines()))
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
             "root@127.0.0.1:/tmp/hkey2"], timeout=60)
        # Extend to 8 concurrent persistent: soak3/soak4 in slots 7,8
        # (IPs .17/.18).  Sequential adds here; slot-allocation races
        # are already covered by the concurrent soak1/soak2 boot.
        step("soak: boot soak3/soak4 (slots 7,8; 8 concurrent total)")
        guest_try("rm -f /tmp/add78.done; nohup sh -c "
                  f"'{BASE}/bin/subhurd-add soak3; {BASE}/bin/subhurd-add soak4; "
                  "echo ADD78:done > /tmp/add78.done' "
                  ">/tmp/add78.log 2>&1 &")
        deadline = time.time() + 300
        done78 = ""
        while time.time() < deadline:
            time.sleep(5)
            out, _e, _r = guest_ssh(
                "cat /tmp/add78.done /tmp/add78.log 2>/dev/null",
                timeout=20, check=False)
            if out:
                done78 = out
            if "ADD78:done" in done78:
                break
        if "ADD78:done" not in done78:
            raise Fail(f"soak3/4 boot failed:\n{done78[-2000:]}")
        for name, ip in (("soak1", "10.0.2.14"), ("soak2", "10.0.2.16"),
                         ("soak3", "10.0.2.17"), ("soak4", "10.0.2.18")):
            out = guest_try(
                f"chmod 0600 /tmp/hkey2; KN=/tmp/kh.$$; "
                f"timeout 20 ssh -i /tmp/hkey2 -o StrictHostKeyChecking=no "
                f"-o UserKnownHostsFile=$KN -o ConnectTimeout=8 root@{ip} "
                f"'hostname; id -u' 2>&1; rm -f $KN")
            slines = [l for l in out.splitlines()
                      if l.strip() and not l.startswith("Warning:")]
            if slines[:2] != [name, "0"]:
                raise Fail(f"{name} login: got {slines!r}, want [{name!r}, '0']")
            step(f"  {name} ({ip}) login OK")
        # Re-verify demo after soak boots (fabric isolation).
        out = guest_try(
            f"KN=/tmp/kh.$$; timeout 20 ssh -i /tmp/hkey2 "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=$KN "
            "-o ConnectTimeout=8 root@10.0.2.11 'hostname; id -u' 2>&1; rm -f $KN")
        dlines = [l for l in out.splitlines()
                  if l.strip() and not l.startswith("Warning:")]
        if dlines[:2] != ["demo", "0"]:
            raise Fail(f"demo re-login after soak: {dlines!r}")
        step("  demo re-login after soak OK")

        # Parked-pool gate: -k 1 must refill a warm parked subhurd
        # (refill loop forks boot_eph(parked=1)) and claim_parked()
        # must hand it out by atomic rename, so the login is fast
        # (no cold boot).  Cold-boot (-k 0) remains the fallback in
        # handle_client if no parked subhurd is ready.
        step("parked-pool gate login (guest :3399, -k 1, masked)")
        run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
             "root@127.0.0.1:/tmp/hkey2"], timeout=60)
        # Gate -m: every ephemeral (parked or cold) must get the mask
        # list staged per-subhurd.  Mask an image file and check it
        # inside the claimed ephemeral over the gate SSH session.
        guest_try("printf '/etc/motd\\n' > /tmp/gate-masks.txt")
        guest_try("chmod 0600 /tmp/hkey2; rm -f /tmp/gate.pid; "
                  f"setsid nohup env SUBHURD_BOOT_TIMEOUT=120 "
                  f"{BASE}/bin/subhurd-gate "
                  f"-p {GATE_PORT} -k 1 -c 6 -m /tmp/gate-masks.txt > /tmp/gate.log 2>&1 "
                  ">/dev/null 2>&1 < /dev/null & "
                  "echo $! > /tmp/gate.pid; sleep 3; cat /tmp/gate.pid; "
                  "cat /tmp/gate.log; "
                  f"timeout 4 bash -c \"exec 3<>/dev/tcp/127.0.0.1/{GATE_PORT}; echo GATE_LISTEN_OK\" 2>&1 | head -2")
        # Wait for refill to park one ephemeral (boot takes ~30-90s).
        parked_name = ""
        deadline = time.time() + 240
        while time.time() < deadline:
            time.sleep(5)
            out, _e, _r = guest_ssh(
                f"for d in {BASE}/eph-*/pids/parked; do "
                f"test -f $d && basename $(dirname $(dirname $d)); done | head -1",
                timeout=20, check=False)
            cand = (out or "").strip().splitlines()
            if cand and cand[0].strip():
                parked_name = cand[0].strip()
                break
        if not parked_name.startswith("eph-"):
            raise Fail(f"gate pool never parked a subhurd (got {parked_name!r})")
        step(f"  parked ready ({parked_name}); claiming via gate")
        t0 = time.time()
        out = guest_try(
            f"timeout 30 ssh -i /tmp/hkey2 -p {GATE_PORT} "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
            "-o ConnectTimeout=15 -o BatchMode=yes root@127.0.0.1 "
            "'hostname; id -u' 2>&1; echo GATE-RC:$?", timeout=45)
        warm_secs = time.time() - t0
        if "GATE-RC:0" not in out:
            raise Fail(f"gate login failed:\n{out[-2000:]}")
        lines = [l for l in out.splitlines()
                 if l.strip() and not l.startswith("GATE-RC")
                 and not l.startswith("Warning:")]
        if lines[:2] != [lines[0], "0"] or not lines[0].startswith("eph-"):
            raise Fail(f"gate login identity wrong: {lines!r}")
        if lines[0] != parked_name:
            raise Fail(f"gate claimed {lines[0]}, want parked {parked_name}")
        step(f"  gate warm login OK ({lines[0]}, {warm_secs:.1f}s)")
        # Refill must eventually park a replacement (or a busy/parked
        # eph must appear); best-effort poll, failure to refill within
        # budget is a pool bug worth failing on.
        refilled = ""
        deadline = time.time() + 180
        while time.time() < deadline:
            time.sleep(5)
            out, _e, _r = guest_ssh(
                f"for d in {BASE}/eph-*/pids/parked; do "
                f"test -f $d && basename $(dirname $(dirname $d)); done | head -1",
                timeout=20, check=False)
            cand = (out or "").strip().splitlines()
            if cand and cand[0].strip():
                refilled = cand[0].strip()
                break
        if not refilled.startswith("eph-"):
            raise Fail("gate pool did not refill after warm claim")
        step(f"  pool refilled ({refilled})")
        # Rapid warm cycles: two more claims against the refilled
        # pool (each claim is warm; refill runs concurrently).
        # Catches slot-reuse / refill races that a single claim misses.
        for cycle in (2, 3):
            # Cycle 2 also checks the gate mask (/etc/motd truncated).
            remote = ("'hostname; id -u; wc -c < /etc/motd'" if cycle == 2
                      else "'hostname; id -u'")
            out = guest_try(
                f"timeout 30 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                f"-o ConnectTimeout=15 -o BatchMode=yes root@127.0.0.1 "
                f"{remote} 2>&1; echo GATE-RC:$?", timeout=45)
            if "GATE-RC:0" not in out:
                raise Fail(f"gate cycle {cycle} failed:\n{out[-2000:]}")
            clines = [l for l in out.splitlines()
                      if l.strip() and not l.startswith("GATE-RC")
                      and not l.startswith("Warning:")]
            if clines[:2] != [clines[0], "0"] or not clines[0].startswith("eph-"):
                raise Fail(f"gate cycle {cycle} identity wrong: {clines!r}")
            if cycle == 2:
                try:
                    motd = int(clines[2].strip())
                except (IndexError, ValueError):
                    raise Fail(f"gate cycle 2 motd size unparsable: {clines!r}")
                if motd != 0:
                    raise Fail(f"gate mask not applied: motd {motd} bytes")
            step(f"  gate warm cycle {cycle} OK ({clines[0]})"
                 + (" [masked]" if cycle == 2 else ""))
            # Wait for refill before next cycle (pool size 1).
            deadline = time.time() + 180
            again = ""
            while time.time() < deadline:
                time.sleep(5)
                out2, _e, _r = guest_ssh(
                    f"for d in {BASE}/eph-*/pids/parked; do "
                    f"test -f $d && basename $(dirname $(dirname $d)); done | head -1",
                    timeout=20, check=False)
                cand = (out2 or "").strip().splitlines()
                if cand and cand[0].strip():
                    again = cand[0].strip()
                    break
            if not again.startswith("eph-"):
                raise Fail(f"gate pool did not refill after cycle {cycle}")
        # Concurrent clients: two SSH sessions through the gate at
        # once.  Pool holds 1 parked, so one claims warm and the
        # other must cold-boot concurrently -- distinct eph names,
        # no slot/name collision.  Both run `sleep` inside so the
        # sessions overlap; gate handlers fork per connection.
        step("concurrent gate clients (warm + cold-boot overlap)")
        conc = guest_try(
            f"timeout 100 ssh -i /tmp/hkey2 -p {GATE_PORT} "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
            "-o ConnectTimeout=90 -o BatchMode=yes root@127.0.0.1 "
            "'hostname; sleep 8; id -u' > /tmp/conc1.out 2>&1 & "
            f"timeout 100 ssh -i /tmp/hkey2 -p {GATE_PORT} "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
            "-o ConnectTimeout=90 -o BatchMode=yes root@127.0.0.1 "
            "'hostname; sleep 8; id -u' > /tmp/conc2.out 2>&1 & "
            "wait; echo CONC1:; cat /tmp/conc1.out; echo CONC2:; cat /tmp/conc2.out",
            timeout=150)
        conc_lines = [l.strip() for l in conc.splitlines()
                      if l.strip() and not l.startswith("Warning:")]
        try:
            i1 = conc_lines.index("CONC1:")
            i2 = conc_lines.index("CONC2:")
        except ValueError:
            raise Fail(f"concurrent gate output unparsable: {conc_lines!r}")
        h1, h2 = conc_lines[i1 + 1], conc_lines[i2 + 1]
        if not (h1.startswith("eph-") and h2.startswith("eph-")):
            raise Fail(f"concurrent identities wrong: {h1!r} {h2!r}")
        if h1 == h2:
            raise Fail(f"concurrent sessions collided on {h1!r}")
        step(f"  concurrent OK ({h1} + {h2})")
        # Cold-only concurrency: restart gate with -k 0 (no pool) and
        # fire two simultaneous cold boots.  Historically the flaky
        # path (proc relay under churn); both must still land with
        # distinct identities.
        step("cold-only concurrent gate boots (-k 0 x2)")
        guest_try("kill $(cat /tmp/gate.pid) 2>/dev/null; sleep 3; "
                  f"setsid nohup env SUBHURD_BOOT_TIMEOUT=120 "
                  f"{BASE}/bin/subhurd-gate "
                  f"-p {GATE_PORT} -k 0 -c 4 > /tmp/gate.log 2>&1 "
                  ">/dev/null 2>&1 < /dev/null & echo $! > /tmp/gate.pid; sleep 3")
        conc = guest_try(
            f"timeout 140 ssh -i /tmp/hkey2 -p {GATE_PORT} "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
            "-o ConnectTimeout=120 -o BatchMode=yes root@127.0.0.1 "
            "'hostname; id -u' > /tmp/cold1.out 2>&1 & "
            f"timeout 140 ssh -i /tmp/hkey2 -p {GATE_PORT} "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
            "-o ConnectTimeout=120 -o BatchMode=yes root@127.0.0.1 "
            "'hostname; id -u' > /tmp/cold2.out 2>&1 & "
            "wait; echo COLD1:; cat /tmp/cold1.out; echo COLD2:; cat /tmp/cold2.out",
            timeout=180)
        cold_lines = [l.strip() for l in conc.splitlines()
                      if l.strip() and not l.startswith("Warning:")]
        try:
            j1 = cold_lines.index("COLD1:")
            j2 = cold_lines.index("COLD2:")
        except ValueError:
            raise Fail(f"cold concurrent output unparsable: {cold_lines!r}")
        c1, c2 = cold_lines[j1 + 1], cold_lines[j2 + 1]
        if not (c1.startswith("eph-") and c2.startswith("eph-")) or c1 == c2:
            raise Fail(f"cold concurrent identities wrong: {c1!r} {c2!r}")
        step(f"  cold concurrent OK ({c1} + {c2})")
        # Stale reclaim: kill demo2's boot+splice pids (simulate crash),
        # verify subhurd-list flags stale, subhurd-add restarts it in
        # place (same slot/IP) and login works again.
        step("stale reclaim (kill demo2 boot/splice, re-add)")
        guest_try(f"B={BASE}/demo2/pids; "
                  "kill $(cat $B/splice) $(cat $B/boot) 2>/dev/null; sleep 3; "
                  f"{BASE}/bin/subhurd-list | grep -E 'demo2|stale' || true")
        # Re-add in background (waits for sshd); poll for completion.
        guest_try(f"rm -f /tmp/readd.done; nohup sh -c "
                  f"'{BASE}/bin/subhurd-add demo2; echo READD:$? > /tmp/readd.done' "
                  ">/tmp/readd.log 2>&1 &")
        deadline = time.time() + 180
        readd = ""
        while time.time() < deadline:
            time.sleep(5)
            out, _e, _r = guest_ssh(
                "cat /tmp/readd.done /tmp/readd.log 2>/dev/null",
                timeout=20, check=False)
            if out:
                readd = out
            if "READD:" in readd:
                break
        if "READD:0" not in readd:
            raise Fail(f"stale re-add failed:\n{readd[-2000:]}")
        cfg = guest_try(f"cat {BASE}/demo2/config")
        if "slot 2" not in cfg or "ip 10.0.2.12" not in cfg:
            raise Fail(f"demo2 slot/IP changed on reclaim: {cfg!r}")
        out = guest_try(
            f"KN=/tmp/kh.$$; timeout 20 ssh -i /tmp/hkey2 "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=$KN "
            "-o ConnectTimeout=8 root@10.0.2.12 'hostname; id -u' 2>&1; rm -f $KN")
        rlines = [l for l in out.splitlines()
                  if l.strip() and not l.startswith("Warning:")]
        if rlines[:2] != ["demo2", "0"]:
            raise Fail(f"demo2 after reclaim: {rlines!r}")
        step("  stale reclaim OK (slot 2, login restored)")
        # Best-effort: the gate teardown is exactly where the guest
        # has been observed to wedge under rapid boot cycles
        # (pre-existing /hurd/proc fragility); the login already
        # succeeded, so do not fail the smoke on cleanup ssh loss.
        try:
            guest_try("kill $(cat /tmp/gate.pid) 2>/dev/null; sleep 2; rm -f /tmp/hkey2",
                      timeout=20)
        except Exception:
            pass

        step("teardown subhurds (best-effort: guest may wedge on")
        step("  teardown under the known proc fragility; the VM is")
        step("  quit by cleanup regardless)")
        try:
            guest_try(f"{BASE}/bin/subhurd-del demo 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del demo2 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del masked 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak1 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak2 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak3 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak4 2>/dev/null; sync",
                      timeout=90)
        except Exception:
            pass

        print("\nSMOKE PASS")
        return 0
    except Fail as e:
        print(f"\nSMOKE FAIL: {e}", file=sys.stderr)
        return 1
    finally:
        # Always snapshot diagnostics (cheap, and --keep-vm users
        # still get the log text even if the guest later wedges).
        for remote, local in (("cat /tmp/apply.log 2>/dev/null", "apply.log"),
                              ("cat /tmp/addboth.log 2>/dev/null", "addboth.log"),
                              ("cat /tmp/gate.log 2>/dev/null", "gate.log")):
            try:
                out, _e, _r = guest_ssh(remote, timeout=15, check=False)
                if out.strip():
                    dst = os.path.join("/tmp", f"smoke-{NAME}-{local}")
                    with open(dst, "w") as fh:
                        fh.write(out)
                    print(f"  saved {dst} ({len(out)} bytes)")
                    print("  --- tail ---")
                    print("\n".join("  "+l for l in out.splitlines()[-25:]))
            except Exception:
                pass
        if not args.keep_vm:
            try:
                guest_try(f"{BASE}/bin/subhurd-del demo 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del demo2 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del masked 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del soak1 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del soak2 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak3 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak4 2>/dev/null; sync",
                          timeout=30)
            except Exception:
                pass
            monitor_quit(monitor_sock)


if __name__ == "__main__":
    sys.exit(main())
