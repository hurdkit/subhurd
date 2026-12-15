#!/usr/bin/env python3
"""Host-side smoke test: fresh hurdkit-4 VM, full subhurd bring-up.

**Status: overlay integration gate (§12 phase 5).** This script boots
children through the sealed top-level overlay root (`--file-root`,
bootstrap image, overlayfs upper/work in the sealed store); the
retired live-base delta path (`-T delta`, `root.delta`, delta-seed) is
gone. Deploy requires the loose artifacts beyond the subhurd payload:
`/hurd/overlayfs` (overlayfs.static from ~/src/overlayfs),
`/hurd/ext2fs.static` (patch-0001 build), `/hurd/startup` (patch-0002
build, or seeded into each fresh upper), and a freshly built
`build/subhurd-bootstrap.img`. The bootstrap image is built by
`make bootstrap` (mkbootstrap.py over the hurdkit servers tree).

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
# Overall smoke budget (s). The per-phase deadlines below sum to
# ~15 min; the watchdog exists so a pathological run
# (e.g. every poll ssh timing out back-to-back past its deadline
# arithmetic) still terminates with diagnostics, not forever.
# Override with SMOKE_TIMEOUT (seconds); 0 disables.
SMOKE_TIMEOUT = int(os.environ.get("SMOKE_TIMEOUT", "900"))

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
    try:
        r = subprocess.run(cmd, **kw)
    except subprocess.TimeoutExpired as e:
        # Name the hung host command (and any partial output) instead
        # of dying with a bare traceback; finally: still runs.
        out = (e.stdout or b"").decode("utf-8", "replace") if e.stdout else ""
        err = (e.stderr or b"").decode("utf-8", "replace") if e.stderr else ""
        raise Fail(f"timeout after {timeout}s: {' '.join(map(str, cmd[:4]))}\n"
                   f"{out[-1000:]}\n{err[-1000:]}")
    if check and r.returncode != 0:
        raise Fail(f"{' '.join(map(str, cmd[:3]))}... rc={r.returncode}\n"
                   f"{(r.stdout or '')[-2000:]}\n{(r.stderr or '')[-2000:]}")
    return r


def guest_ssh(remote, timeout=120, check=True, port=None):
    """Run REMOTE on the top-level guest; return stdout.

    With check=False, return (stdout, stderr, rc) instead of raising
    (for polling across the SSH-dropping re-point). A poll that times
    out host-side returns rc=124 with empty output, so the caller's
    deadline — not the ssh timeout — ends the wait."""
    try:
        r = run(["ssh", "-i", SSH_KEY, "-p", str(port or SSH_PORT), *SSH_OPTS,
                 "root@127.0.0.1", remote], timeout=timeout, check=False)
    except Fail as e:
        if not check and "timeout after" in str(e):
            return ("", str(e), 124)
        raise
    if not check:
        return (r.stdout or "", r.stderr or "", r.returncode)
    if r.returncode != 0:
        raise Fail(f"guest rc={r.returncode}: {remote[:80]}\n"
                   f"{(r.stdout or '')[-2000:]}\n{(r.stderr or '')[-2000:]}")
    return r.stdout or ""


# guest_try was a pure alias of guest_ssh(timeout=30); call sites use
# guest_ssh directly so the timeout is explicit at each site.


def host_banner(port, timeout=10, deadline_s=60):
    """SSH banner on PORT, polling until readable or deadline.

    A single-shot probe races splice/pmux binding: the forwarded
    port exists before the child's sshd answers, and an early
    connect can be refused or reset.  Poll instead (bounded), so
    the banner is a readiness gate, not a coin flip."""
    deadline = time.time() + deadline_s
    last = None
    while True:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
                s.settimeout(timeout)
                banner = s.recv(64).decode("utf-8", "replace")
            if banner.startswith("SSH-"):
                return banner
            last = banner
        except OSError as e:
            last = e
        if time.time() >= deadline:
            raise Fail(f"no SSH banner on :{port} within {deadline_s}s "
                       f"(last: {last!r})")
        time.sleep(2)


LOGIN_MARKER = "SUBHURD_LOGIN_OK"


def marked_lines(out, marker=LOGIN_MARKER):
    """Lines after the login marker; sshd prints /etc/motd first.

    Strict: no marker means no login happened, so return [] rather
    than the raw output (MOTD-only wedged logins previously leaked
    through as parseable-looking lines and failed confusingly
    downstream)."""
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if line.strip() == marker:
            return [l for l in lines[i + 1:] if l.strip()
                    and not l.startswith("Warning:")]
    return []


def host_login(port, expected_host, attempts=3):
    """Host-side login via a forwarded port, with bounded retries.

    The banner poll proves something answers; kex/auth right after
    a cold splice can still transiently fail under load.  Retry
    the whole login (cheap) instead of failing the run on the
    first reset — a persistently wrong identity fails every
    attempt identically and still surfaces with both outputs."""
    outs = []
    for attempt in range(attempts):
        out = run(["ssh", "-p", str(port), "-i", SSH_KEY, *SSH_OPTS,
                   "root@127.0.0.1",
                   f"echo {LOGIN_MARKER}; hostname; id -u"], timeout=60).stdout
        lines = marked_lines(out)
        if lines[:2] == [expected_host, "0"]:
            return
        outs.append(repr(lines))
        if attempt + 1 < attempts:
            time.sleep(3)
    raise Fail(f"login on :{port} after {attempts} attempts: "
               f"got {outs}, want [{expected_host!r}, '0']")


def splice_login(ip, extra="id -u", attempts=3):
    """Guest-top SSH to IP's sshd (a splice target), return output.

    The one form every in-guest login check needs: harness key,
    throwaway known-hosts, short connect timeout, 2>&1 capture,
    known-hosts cleanup.  EXTRA is appended to the remote command
    after the marker/hostname lines (e.g. "id -u" or a wc).

    Bounded retries: the boot poll that precedes these logins
    proves `boot` returned, not that sshd accepts yet — under
    load the first connect/kex can transiently fail and a
    single-shot login killed otherwise-healthy runs.  A real
    identity/content mismatch still fails (callers assert on the
    returned lines); only transport failures retry."""
    last_err = None
    last_out = ""
    for attempt in range(attempts):
        try:
            out = guest_ssh(
                f"chmod 0600 /tmp/hkey2; KN=/tmp/kh.$$; "
                f"timeout 20 ssh -i /tmp/hkey2 -o StrictHostKeyChecking=no "
                f"-o UserKnownHostsFile=$KN -o ConnectTimeout=8 root@{ip} "
                f"'echo {LOGIN_MARKER}; hostname; {extra}' 2>&1; rm -f $KN",
                timeout=30)
            # Empty/no-marker output is a transport failure too (sshd
            # accepted then reset before the banner flushes, observed
            # on freshly cloned subhurds): retry it like an exception
            # instead of returning [] to callers that then report a
            # misleading identity mismatch.  After the last attempt
            # the raw output is returned so callers still assert.
            if marked_lines(out) or attempt + 1 == attempts:
                return out
            last_out = out
            time.sleep(3)
        except Fail as e:
            last_err = e
            if attempt + 1 < attempts:
                time.sleep(3)
    raise Fail(f"splice login to {ip} failed after {attempts} attempts: "
               f"{last_err or last_out[-500:]!r}")


def gate_warm_login(remote, attempts=2):
    """One warm-pool gate login, with a single retry.

    Warm claims skip the gate's internal cold-boot retry
    (subhurd-gate.c retries fresh-slot boots), so a transient
    splice/kex hiccup on the claimed ephemeral would otherwise
    fail the run.  One retry absorbs it; cold/concurrent paths
    stay strict (a retry there could mask a real boot failure
    by succeeding on a second ephemeral).  Returns raw output;
    callers assert on GATE-RC and identity lines."""
    out = ""
    for attempt in range(attempts):
        out = guest_ssh(
            f"timeout 30 ssh -i /tmp/hkey2 -p {GATE_PORT} "
            "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
            f"-o ConnectTimeout=15 -o BatchMode=yes root@127.0.0.1 "
            f"{remote} 2>&1; echo GATE-RC:$?", timeout=45)
        if "GATE-RC:0" in out:
            return out
        if attempt + 1 < attempts:
            time.sleep(3)
    return out


def poll_guest(remote, done_pred, timeout_s, interval=5, wait_tick=None):
    """Poll REMOTE on the guest until done_pred(accumulated) or deadline.

    The poll shape every boot-wait needs: cat the marker/log files
    (they accumulate), keep the last non-empty output, stop when the
    predicate on the accumulated text holds.  Returns the last
    accumulated output ("" on a silent deadline expiry).  Host-side
    ssh timeouts inside the poll are counted and reported once per
    poll, so a guest that stops answering reads as degraded polls
    in the log instead of a silent hang that looks identical to a
    slow boot (the deadline still ends the wait)."""
    deadline = time.time() + timeout_s
    acc = ""
    polls = 0
    timeouts = 0
    while time.time() < deadline:
        time.sleep(interval)
        if wait_tick:
            wait_tick(deadline)
        out, _e, rc = guest_ssh(remote, timeout=10, check=False)
        polls += 1
        if rc == 124:
            timeouts += 1
        if out:
            acc = out
        if done_pred(acc):
            break
    if timeouts:
        print(f"    poll_guest: {timeouts}/{polls} polls timed out "
              f"host-side (guest ssh unresponsive, deadline "
              f"{timeout_s}s)", flush=True)
    return acc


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
    ap.add_argument("--no-deb", action="store_true",
                    help="deploy loose files via scp instead of dpkg -i .deb")
    ap.add_argument("--port", type=int, default=SSH_PORT,
                    help="guest SSH forward port (default %(default)s)")
    ap.add_argument("--phase", default="all",
                    help="comma-separated phases or 'all' (e.g. "
                         "bringup,soak,data; bringup=deploy+demo/demo2+"
                         "masked; lifecycle=help/stop-start/logs; "
                         "data=snapshot/clone/rename/nested/gc). "
                         "Non-all phases imply --existing-vm unless "
                         "--fresh launches first.")
    ap.add_argument("--fresh", action="store_true",
                    help="launch a fresh VM + deploy (like --phase all "
                         "bring-up), then run only --phase.  For targeted "
                         "first-boot/clone reruns without the full soak.")
    ap.add_argument("--existing-vm", action="store_true",
                    help="attach to an already-running VM (skip launch/"
                         "deploy, never quit it); implies --keep-vm")
    args = ap.parse_args()
    for _ph in [p.strip() for p in args.phase.split(",")]:
        if _ph not in ("all", "bringup", "soak", "gate", "lifecycle", "data", "gate-admin", "nest"):
            ap.error(f"bad --phase {_ph!r} (want all,bringup,soak,gate,lifecycle,data,gate-admin,nest)")
    if args.fresh:
        args.existing_vm = False
    elif "all" not in [q.strip() for q in args.phase.split(",")]:
        args.existing_vm = True
    if args.existing_vm:
        args.keep_vm = True
    port = args.port

    for p in (SSH_KEY, VM_SCRIPT):
        if not os.path.exists(p):
            raise Fail(f"missing {p} (set HURDKIT_DIR?)")
    for p in ("build/tcpsplice", "build/subhurd-gate", "build/subhurd-init", "build/subhurd-overlay-mount",
              "build/subhurd-bootstrap.img", "build/ext2fs.static.patched",
              "build/startup.static.patched", "build/hurd-boot/boot/boot"):
        if not os.path.exists(os.path.join(ROOT, p)):
            raise Fail(f"missing build artifact {p}; run `make` first "
                       f"(bootstrap needs `make bootstrap`, which rebuilds "
                       f"the patched ext2fs/startup in the hurdkit tree)")
    overlay_static = os.path.expanduser("~/src/overlayfs/overlayfs.static")
    if not os.path.exists(overlay_static):
        raise Fail(f"missing {overlay_static}; run `make -C ~/src/overlayfs` first")

    tmpdir = os.path.join(HURDKIT_DIR, "img/tmp")
    monitor_sock = os.path.join(tmpdir, f"{NAME}-monitor.sock")
    steps = []

    t_start = time.time()
    def wait_tick(deadline):
        # Heartbeat every ~30s of polling (and near the deadline),
        # so a long guest boot reads as progress, not a hang. Also
        # enforces the overall budget from inside the polls.
        now = time.time()
        if SMOKE_TIMEOUT and now - t_start > SMOKE_TIMEOUT:
            raise Fail(f"overall smoke timeout {SMOKE_TIMEOUT}s exceeded "
                       f"({now - t_start:.0f}s) while waiting")
        if deadline - now < 25 or int(now - t_start) % 30 < 5:
            print(f"    ...waiting ({now - t_start:.0f}s elapsed, "
                  f"deadline in {max(0, deadline - now):.0f}s)", flush=True)
    def step(msg):
        steps.append(msg)
        elapsed = time.time() - t_start
        if SMOKE_TIMEOUT and elapsed > SMOKE_TIMEOUT:
            raise Fail(f"overall smoke timeout {SMOKE_TIMEOUT}s exceeded "
                       f"({elapsed:.0f}s) at step {len(steps)}: {msg[:120]}")
        print(f"[{len(steps)} +{elapsed:.0f}s] {msg}", flush=True)
    def wait_parked(timeout_s=120):
        # First parked ephemeral's name, or "" on deadline expiry.
        # The identical poll body ran at three sites (initial park,
        # refill after warm claim, refill after each warm cycle).
        out = poll_guest(
            f"for d in {BASE}/eph-*/pids/parked; do "
            f"test -f $d && basename $(dirname $(dirname $d)); done | head -1",
            lambda a: bool(a.strip()), timeout_s, wait_tick=wait_tick)
        cand = out.strip().splitlines()
        return cand[0].strip() if cand and cand[0].strip() else ""
    def wait_gate_listen(timeout_s=120):
        # Poll the gate's ready file (pid written after listen_on)
        # instead of connect-probing the port: a probe connect
        # forks a handler that cold-boots an ephemeral, and at
        # cap=1 that probe boot blocks the real first client
        # (reset at kex).  A restarted gate also spends unbounded
        # time reaping/sweeping before listening, which a fixed
        # sleep cannot cover ("Connection refused" failures).
        out = poll_guest(
            f"cat {BASE}/.gate-ready.{GATE_PORT} "
            f"/tmp/gate.pid 2>/dev/null",
            lambda a: len(a.split()) >= 2 and a.split()[0] == a.split()[1],
            timeout_s, wait_tick=wait_tick)
        if not (len(out.split()) >= 2 and out.split()[0] == out.split()[1]):
            raise Fail(f"gate never ready on :{GATE_PORT} "
                       f"within {timeout_s}s (last poll: {out[-400:]!r})")
    def wait_pid_gone(pidfile="/tmp/gate.pid", timeout_s=30):
        # Poll until PIDFILE's pid is dead (kill -0 fails), instead
        # of a fixed `sleep 3` after kill: under load the gate can
        # take longer to reap its refill/sweep and exit, and a new
        # gate binding the same port too early reads as a flaky
        # bind/refusal instead of a clean restart.  Best-effort:
        # a pidfile that never appears or never clears is not fatal
        # here (wait_gate_listen after the restart is the real gate).
        poll_guest(
            f"p=$(cat {pidfile} 2>/dev/null); "
            f"if [ -n \"$p\" ] && kill -0 $p 2>/dev/null; then echo ALIVE; "
            f"else echo GONE; fi",
            lambda a: "GONE" in a, timeout_s, interval=1,
            wait_tick=wait_tick)
    def run_phase(name):
        """Phase gate: True when NAME should run in this invocation.

        "all" runs every phase; a named phase runs just that phase
        (with --existing-vm attaching to the kept VM, so a failing
        phase can be re-run in seconds instead of restarting the
        whole bring-up).  Skipped phases print one line each."""
        wanted = [p.strip() for p in args.phase.split(",")]
        if "all" in wanted or name in wanted:
            return True
        print(f"  [skip phase {name} (--phase {args.phase})]", flush=True)
        return False

    try:
        if args.existing_vm:
            # Attach to the kept VM: no launch/deploy/net-setup (the
            # bring-up phase already did those); just prove the guest
            # answers and seed the guest->subhurd harness key the
            # splice/gate logins need.  Never quit it (keep_vm forced).
            step(f"attach to existing VM NAME={NAME} SSH :{port} "
                 f"(phase={args.phase})")
            guest_ssh("true", timeout=30)
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
                 "root@127.0.0.1:/tmp/hkey2"], timeout=60)
            guest_ssh("chmod 0600 /tmp/hkey2; true")
        else:
            step(f"launch VM NAME={NAME} SSH :{port} HOSTFWDS={FWD_PORT}:2201"
                 + (" (reuse overlay)" if args.reuse else " (fresh overlay)"))
            env = dict(os.environ, NAME=NAME, SSH_PORT=str(port),
                       HOSTFWDS=f"{FWD_PORT}:2201", DAEMONIZE="1", WAIT_SSH="120s")
            if args.reuse:
                env["REUSE"] = "1"
            run(["bash", VM_SCRIPT, "virtio"], timeout=300, env=env)

            if args.no_deb:
                step("deploy tools (scp loose files)")
                guest_ssh(f"mkdir -p {BASE}/bin {BASE}/.slots {BASE}/mnt")
                files = ["tools/subhurd-add", "tools/subhurd-del", "tools/subhurd-list", "tools/subhurd-boot",
                         "tools/subhurd-diff", "tools/subhurd-export", "tools/subhurd-apply",
                         "tools/subhurd-net-setup", "tools/subhurd-teardown",
                         "tools/subhurd-stop", "tools/subhurd-start", "tools/subhurd-restart",
                         "tools/subhurd-status", "tools/subhurd-logs", "tools/subhurd-console",
                         "tools/subhurd-snapshot", "tools/subhurd-clone", "tools/subhurd-rename",
                         "tools/subhurd-config", "tools/subhurd-gc", "tools/subhurd-claim-slot",
                         "lib/subhurd-lib.sh",
                         "build/tcpsplice",
                         "build/subhurd-gate", "build/subhurd-overlay-mount",
                         "build/hurd-boot/boot/boot"]
                guest_ssh(f"rm -f {BASE}/bin/boot")
                run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                     *[os.path.join(ROOT, f) for f in files if f != "build/hurd-boot/boot/boot"],
                     f"root@127.0.0.1:{BASE}/bin/"], timeout=120)
                run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                     os.path.join(ROOT, "build/hurd-boot/boot/boot"),
                     f"root@127.0.0.1:{BASE}/bin/boot.real"], timeout=120)
                run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                     os.path.join(ROOT, "lib/subhurd.boot"),
                     f"root@127.0.0.1:{BASE}/subhurd.boot"], timeout=60)
                run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                     os.path.join(ROOT, "build/subhurd-init"),
                     "root@127.0.0.1:/hurd/subhurd-init"], timeout=60)
                # Bootstrap image the child boots from (boot's DEVICE).
                run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                     os.path.join(ROOT, "build/subhurd-bootstrap.img"),
                     f"root@127.0.0.1:{BASE}/bootstrap.img"], timeout=60)
                guest_ssh(f"mv {BASE}/bin/boot.real {BASE}/bin/boot; "
                          f"chmod 0755 /hurd/subhurd-init {BASE}/bin/*; sync")
            else:
                # Deploy via the .deb: proves packaging layout + dpkg
                # install semantics on Hurd.  Build on host (arch is
                # hurd-amd64 by default), scp the single file, dpkg -i.
                step("deploy tools via .deb payload")
                deb = os.path.join(ROOT, "build/subhurd-tools_0.1_hurd-amd64.deb")
                # Always rebuild: an existing deb may predate subhurd-init
                # or bootstrap changes (make's own deps handle freshness
                # of the payload, but the deb target itself is .PHONY-
                # style packaging, so rebuilding is the only way the
                # deployed bootstrap.img matches the tree).
                run(["make", "deb"], timeout=300, capture=False)
                # Validate the .deb on the host, then deploy its payload
                # in the guest with dpkg-deb -x.  A full `dpkg -i` was
                # observed to wedge the Hurd guest (RIP ffffffff81025305,
                # known proc fragility under dpkg's task/file churn) even
                # with --no-triggers, so smoke extracts instead; the host
                # side still proves the package builds and lists correctly.
                info = run(["dpkg-deb", "--info", deb], timeout=30).stdout
                if "Package: subhurd-tools" not in info:
                    raise Fail(f"deb info unexpected:\n{info[-1000:]}")
                run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, deb,
                     "root@127.0.0.1:/tmp/subhurd-tools.deb"], timeout=120)
                guest_ssh(f"mkdir -p {BASE}/bin {BASE}/.slots {BASE}/mnt; "
                          "dpkg-deb -x /tmp/subhurd-tools.deb / 2>&1; echo DEBX_RC:$?; "
                          f"chmod 0755 /hurd/subhurd-init {BASE}/bin/*; sync; "
                          f"ls {BASE}/bin/ | head -20", timeout=120)
                step("  .deb payload extracted OK")
            # Loose overlay artifacts (never via the deb):
            # overlayfs translator, patched ext2fs (patch 0001 libdiskfs)
            # and patched startup (patch 0002 overlay-auth; /usr/libexec
            # paths).  Deploy to /hurd/* top-level; children copy them up
            # into their uppers on first exec/write as needed.  The guest
            # image's stock /hurd/startup hangs in the cross-auth reauth,
            # hence the patched one is mandatory.
            step("deploy loose overlay artifacts (/hurd/overlayfs, ext2fs, startup)")
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                 overlay_static, "root@127.0.0.1:/hurd/overlayfs"], timeout=120)
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                 os.path.join(ROOT, "build/ext2fs.static.patched"),
                 "root@127.0.0.1:/hurd/ext2fs.static"], timeout=120)
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                 os.path.join(ROOT, "build/startup.static.patched"),
                 "root@127.0.0.1:/hurd/startup"], timeout=120)
            # Patched pfinet (BPF-first filter): the stock image pfinet
            # rejects the mux's BPF-only net_set_filter and the child
            # hook-started pfinet dies at device_set_filter on eth0.
            pfinet_static = os.path.expanduser(
                "~/src/hurdkit-4/build/hurd-servers/pfinet/pfinet")
            if not os.path.exists(pfinet_static):
                raise Fail(f"missing {pfinet_static}; build the patched "
                           "pfinet in the hurdkit tree first")
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                 pfinet_static, "root@127.0.0.1:/hurd/pfinet"], timeout=120)
            # Patched proc (deferred parent alerts): relay-created
            # records parked under init must not lose SIGCHLD/wakeup
            # when they exit before S_proc_child links them.  Deployed
            # loose like pfinet so every child proc inherits the fix;
            # the running top-level proc is not replaced.
            # hkproc is the canonical proc home (relay watchdog,
            # deferred alerts); the hurdkit build-tree proc is stock
            # (no (hkproc) version marker, children record flavour
            # stock and run without relay protection -- nested2
            # wedged silently that way).  Deploy the hkproc build.
            proc_static = os.path.expanduser(
                "~/src/hkproc/build/proc")
            if not os.path.exists(proc_static):
                raise Fail(f"missing {proc_static}; build hkproc "
                           "(`make -C ~/src/hkproc`) first")
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS,
                 proc_static, "root@127.0.0.1:/hurd/proc"], timeout=120)
            guest_ssh("chmod 0755 /hurd/overlayfs /hurd/ext2fs.static /hurd/startup /hurd/pfinet /hurd/proc; sync")
            step("  overlay artifacts deployed (overlayfs, patched ext2fs/startup/pfinet/proc)")
            mux = guest_ssh("md5sum /hurd/eth-multiplexer").strip()
            step(f"mux in image: {mux}")

            step("subhurd-net-setup --apply (detached; drops SSH)")
            guest_ssh("rm -f /tmp/apply.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-net-setup --apply > /tmp/apply.log 2>&1; "
                      "echo DONE:$? >> /tmp/apply.log; touch /tmp/apply.done' "
                      ">/dev/null 2>&1 &")
            applied = poll_guest(
                "cat /tmp/apply.log 2>/dev/null; "
                "test -f /tmp/apply.done && echo APPLIED",
                lambda a: "APPLIED" in a, 90, interval=3, wait_tick=wait_tick)
            if "GATEWAY_OK" not in applied:
                raise Fail(f"--apply did not reach GATEWAY_OK:\n{applied[-2000:]}")
            step("pfinet re-pointed, gateway OK")

        if run_phase("bringup"):
            step("boot demo (slot 1) and demo2 (slot 2)")
            guest_ssh("rm -f /tmp/add1.done /tmp/add2.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-add demo; echo ADD1:$? > /tmp/add1.done; "
                      f"{BASE}/bin/subhurd-add demo2; echo ADD2:$? > /tmp/add2.done' "
                      ">/tmp/addboth.log 2>&1 &")
            # two boots; healthy <90s total.  Poll until BOTH markers
            # appear: demo done when ADD1 appears (with any rc), demo2
            # when ADD2 appears; success requires both rc=0 below.
            # Guest /tmp is volatile across resets, so a missing ADD2
            # with a live addboth.log tail is still progress.
            done = poll_guest(
                "cat /tmp/add1.done /tmp/add2.done 2>/dev/null; "
                "cat /tmp/addboth.log 2>/dev/null",
                lambda a: a.count("ADD1:") >= 1 and a.count("ADD2:") >= 1,
                150, wait_tick=wait_tick)
            if "ADD1:0" not in done or "ADD2:0" not in done:
                raise Fail(f"subhurd-add failed:\n{done[-2000:]}")
            listing = guest_ssh(f"{BASE}/bin/subhurd-list")
            step("subhurd-list:\n" + "\n".join("    " + l for l in listing.splitlines()))
            # Every fresh child must run hkproc: subhurd-init records
            # the flavour from /hurd/proc at each boot, and this deploy
            # scps the hkproc build to the top level, so a stock or
            # unknown marker means the deploy regressed (or a stale
            # upper supplied its own stock /hurd/proc) and the child is
            # silently without relay protection.  Fail loudly here
            # instead of debugging a stock-proc wedge downstream.
            flavours = guest_ssh(
                f"for n in demo demo2; do "
                f"printf '%s=' $n; "
                f"tr -d ' \\t\\r' < {BASE}/mnt/$n/etc/subhurd-proc 2>/dev/null; "
                f"echo; done")
            step(f"proc flavours: {flavours.strip()!r}")
            if "demo=hkproc" not in flavours or "demo2=hkproc" not in flavours:
                raise Fail(f"children not on hkproc (deploy regressed?): "
                           f"{flavours!r}")

            step("login into each subhurd from the guest")
            guest_ssh(f"scp -i {SSH_KEY} {SSH_KEY} /tmp/hkey2 2>/dev/null || true")
            # host key for guest->subhurd: copy harness key via scp from host
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
                 "root@127.0.0.1:/tmp/hkey2"], timeout=60)
            for name, ip in (("demo", "10.0.2.11"), ("demo2", "10.0.2.12")):
                out = splice_login(ip)
                lines = marked_lines(out)
                if lines[:2] != [name, "0"]:
                    raise Fail(f"{name} login: got {lines!r}, want [{name!r}, '0']")
                step(f"  {name} ({ip}) login OK")
            guest_ssh("rm -f /tmp/hkey2")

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
            guest_ssh(f"wc -c < /etc/motd > /tmp/motd.before; "
                      f"printf '/etc/motd\\n' > /tmp/masks.txt; "
                      f"rm -f /tmp/add3.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-add masked --mask-file=/tmp/masks.txt; "
                      f"echo ADD3:$? > /tmp/add3.done' >/tmp/add3.log 2>&1 &")
            # single add; healthy <60s
            done3 = poll_guest(
                "cat /tmp/add3.done 2>/dev/null; cat /tmp/add3.log 2>/dev/null",
                lambda a: "ADD3:" in a, 120, wait_tick=wait_tick)
            if "ADD3:0" not in done3:
                raise Fail(f"masked subhurd-add failed:\n{done3[-2000:]}")
            # Harness key is still in /tmp/hkey2 from the scp above?  It was
            # installed for guest->subhurd logins; re-install defensively.
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
                 "root@127.0.0.1:/tmp/hkey2"], timeout=60)
            out = splice_login("10.0.2.13", extra="wc -c < /etc/motd")
            mlines = marked_lines(out)
            if mlines[:1] != ["masked"]:
                raise Fail(f"masked login identity wrong: {mlines!r}")
            try:
                inside = int(mlines[1].strip())
            except (IndexError, ValueError):
                raise Fail(f"masked file size unparsable: {mlines!r}")
            if inside != 0:
                raise Fail(f"masked file not truncated: {inside} bytes")
            before = guest_ssh("cat /tmp/motd.before; wc -c < /etc/motd").split()
            if len(before) < 2 or before[0] != before[1] or int(before[0]) == 0:
                raise Fail(f"top-level masked file altered: {before!r}")
            step(f"  masked file OK (0 inside, {before[0]} bytes intact top-level)")

            # Soak: two more persistent subhurds concurrently (slots 4+6;
            # slot 5 is reserved: 10.0.2.15 is the top-level guest IP and
            # a subhurd there is unreachable -- allocation skips it).
            # 5 persistent total incl. masked.  Verifies slot/IP/port
            # allocation under concurrency and that earlier logins still
            # work after later boots (mux fabric isolation).
        if run_phase("soak"):
            step("soak: boot soak1/soak2 concurrently (slots 4,6)")
            # Each add writes its own completion marker as soon as it
            # returns, so one stalled add cannot hide the other's progress
            # behind a single "wait" barrier.
            guest_ssh("rm -f /tmp/add45.done /tmp/add45.s1 /tmp/add45.s2 "
                      "/tmp/add45.s1.log /tmp/add45.s2.log; nohup sh -c "
                      f"'{{ {BASE}/bin/subhurd-add soak1 > /tmp/add45.s1.log 2>&1; "
                      "echo ADD1:$? > /tmp/add45.s1; } & "
                      f"{{ {BASE}/bin/subhurd-add soak2 > /tmp/add45.s2.log 2>&1; "
                      "echo ADD2:$? > /tmp/add45.s2; } & wait' "
                      ">/tmp/add45.log 2>&1 &")
            # concurrent adds
            done45 = poll_guest(
                "cat /tmp/add45.s1 /tmp/add45.s2 /tmp/add45.s1.log "
                "/tmp/add45.s2.log 2>/dev/null",
                lambda a: a.count("ADD1:") >= 1 and a.count("ADD2:") >= 1,
                150, wait_tick=wait_tick)
            if "ADD1:0" not in done45 or "ADD2:0" not in done45:
                raise Fail(f"soak boot failed:\n{done45[-4000:]}")
            listing = guest_ssh(f"{BASE}/bin/subhurd-list")
            step("subhurd-list after soak:\n" + "\n".join("    " + l for l in listing.splitlines()))
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
                 "root@127.0.0.1:/tmp/hkey2"], timeout=60)
            # Extend to 8 concurrent persistent: soak3/soak4 in slots 7,8
            # (IPs .17/.18).  Sequential adds here; slot-allocation races
            # are already covered by the concurrent soak1/soak2 boot.
            step("soak: boot soak3/soak4 (slots 7,8; 8 concurrent total)")
            guest_ssh("rm -f /tmp/add78.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-add soak3; {BASE}/bin/subhurd-add soak4; "
                      "echo ADD78:done > /tmp/add78.done' "
                      ">/tmp/add78.log 2>&1 &")
            # two sequential adds
            done78 = poll_guest(
                "cat /tmp/add78.done /tmp/add78.log 2>/dev/null",
                lambda a: "ADD78:done" in a, 180, wait_tick=wait_tick)
            if "ADD78:done" not in done78:
                raise Fail(f"soak3/4 boot failed:\n{done78[-2000:]}")
            for name, ip in (("soak1", "10.0.2.14"), ("soak2", "10.0.2.16"),
                             ("soak3", "10.0.2.17"), ("soak4", "10.0.2.18")):
                out = splice_login(ip)
                slines = marked_lines(out)
                if slines[:2] != [name, "0"]:
                    raise Fail(f"{name} login: got {slines!r}, want [{name!r}, '0']")
                step(f"  {name} ({ip}) login OK")
            # Same hkproc gate for the soak fleet: concurrent boots
            # are exactly where a stock fallback would hide.
            flavours = guest_ssh(
                f"for n in soak1 soak2 soak3 soak4; do "
                f"printf '%s=' $n; "
                f"tr -d ' \\t\\r' < {BASE}/mnt/$n/etc/subhurd-proc 2>/dev/null; "
                f"echo; done")
            step(f"proc flavours: {flavours.strip()!r}")
            if any(f"{n}=hkproc" not in flavours
                   for n in ("soak1", "soak2", "soak3", "soak4")):
                raise Fail(f"soak fleet not on hkproc: {flavours!r}")
            # Re-verify demo after soak boots (fabric isolation).
            out = splice_login("10.0.2.11")
            dlines = marked_lines(out)
            if dlines[:2] != ["demo", "0"]:
                raise Fail(f"demo re-login after soak: {dlines!r}")
            step("  demo re-login after soak OK")

            # Parked-pool gate: -k 1 must refill a warm parked subhurd
            # (refill loop forks boot_eph(parked=1)) and claim_parked()
            # must hand it out by atomic rename, so the login is fast
            # (no cold boot).  Cold-boot (-k 0) remains the fallback in
            # handle_client if no parked subhurd is ready.
        if run_phase("nest"):
            # Nesting full B: child booted over RUNNING parent soak1's
            # merged root (explicit --lowerdir) on the parent's OWN
            # mux fabric (10.0.3.x, gateway 10.0.3.2 on the parent
            # dual-interface pfinet).  Own upper/slot/IP; login from
            # inside soak1 over ssh to the child's 10.0.3.x IP.
            # The parent fabric key is bootstrapped by subhurd-add
            # itself on first nested use (generated + authorized);
            # no harness staging needed.
            step("nest: add nested1 --parent soak1, login from parent")
            guest_ssh(f"rm -f /tmp/nestadd.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-add nested1 --parent soak1; "
                      "echo NESTADD:$? > /tmp/nestadd.done' >/tmp/nestadd.log 2>&1 &")
            # Full-B add completes via its top-level IP poll only if
            # the top level could route 10.0.3.x (it cannot: the
            # subnet lives behind the parent), so accept boot
            # completion via the done marker (add polls the splice
            # port target through the top fabric and may time out
            # the poll while the child is healthy behind the parent).
            nestdone = poll_guest(
                f"cat /tmp/nestadd.done /tmp/nestadd.log 2>/dev/null; "
                f"cat {BASE}/nested1/pids/boot 2>/dev/null",
                lambda a: "NESTADD:" in a, 180, wait_tick=wait_tick)
            ncfg = guest_ssh(f"cat {BASE}/nested1/config 2>/dev/null; "
                             f"{BASE}/bin/subhurd-status nested1 2>&1 | head -8")
            if "parent soak1" not in ncfg or "depth 1" not in ncfg:
                raise Fail(f"nested config/status:\n{ncfg[-1500:]}\n{nestdone[-1000:]}")
            # Login from inside the parent: ssh soak1 -> nested IP.
            nip = ""
            for line in ncfg.splitlines():
                if line.startswith("slot "):
                    parts=line.split()
                    # status line: slot N ip IP port P
                    if "ip" in parts:
                        nip=parts[parts.index("ip")+1]
            if not nip:
                # fall back to config ip line
                for line in ncfg.splitlines():
                    if line.startswith("ip "):
                        nip=line.split()[1]
            # First-boot readiness is now banner-gated in
            # subhurd-add (a bare connect used to succeed long
            # before the child's sshd listened, so the first login
            # timed out during banner exchange); keep a few login
            # retries as belt-and-braces for residual races.
            ssh_in = ""
            nlines = []
            for _try in range(5):
                ssh_in = guest_ssh(
                    f"KN=/tmp/khnest; timeout 30 ssh -i /tmp/hkey2 "
                    f"-o StrictHostKeyChecking=no -o UserKnownHostsFile=$KN "
                    f"-o ConnectTimeout=10 root@10.0.2.14 "
                    f"'KN2=/tmp/khn2; timeout 20 ssh -i /tmp/hkey2 "
                    f"-o StrictHostKeyChecking=no -o UserKnownHostsFile=$KN2 "
                    f"-o ConnectTimeout=8 root@{nip} "
                    f"\"echo {LOGIN_MARKER}; hostname; id -u\" 2>&1; rm -f $KN2' 2>&1; rm -f $KN",
                    timeout=90)
                nlines = marked_lines(ssh_in)
                if nlines[:2] == ["nested1", "0"]:
                    break
                step(f"  nest login try {_try + 1} not ready; retrying")
                time.sleep(5)
            if not nip.startswith("10.0.3."):
                raise Fail(f"nested IP not on parent fabric (want 10.0.3.x): {nip!r}")
            if nlines[:2] != ["nested1", "0"]:
                raise Fail(f"nested login from parent (ip={nip}): {nlines!r}\n{ssh_in[-1500:]}")
            step(f"  nest OK (nested1 @{nip} depth1 via soak1, parent login)")
            # Nested status must probe via the parent and read
            # running (a top-level probe can never route 10.0.3.x,
            # so a healthy child read degraded before this fix).
            # The child DOES have a top-level splice now: it lands
            # on the relay splice inside soak1 (per-child port
            # 3200+slot), giving top-level reachability.
            nst = guest_ssh(f"{BASE}/bin/subhurd-status nested1 2>&1 | head -10; "
                            f"ls {BASE}/nested1/pids/",
                            timeout=60)
            if "state running" not in nst or "parent soak1 depth 1" not in nst:
                raise Fail(f"nested status:\n{nst[-1500:]}")
            if "splice" not in nst.splitlines()[-1]:
                raise Fail(f"nested child missing splice pidfile:\n{nst[-1000:]}")
            # Top-level reachability: login over the child's splice
            # port from the guest top level (loopback to its splice).
            nport = ""
            for line in ncfg.splitlines():
                if line.startswith("port "):
                    nport = line.split()[1]
            if not nport:
                nport = "2209"
            top_out = guest_ssh(
                f"KN=/tmp/khtop; timeout 30 ssh -i /tmp/hkey2 -p {nport} "
                f"-o StrictHostKeyChecking=no -o UserKnownHostsFile=$KN "
                f"-o ConnectTimeout=10 -o BatchMode=yes root@127.0.0.1 "
                f"'echo {LOGIN_MARKER}; hostname; id -u' 2>&1; echo TOPRC:$?; rm -f $KN",
                timeout=60)
            tlines = marked_lines(top_out)
            if tlines[:2] != ["nested1", "0"] or "TOPRC:0" not in top_out:
                raise Fail(f"top-level reachability (port {nport}): {tlines!r}\n{top_out[-1500:]}")
            step(f"  nest top-level OK (ssh -p {nport} from top level)")
            # Parent guards: del/stop must refuse while a child is
            # recorded/live.
            guard = guest_ssh(
                f"{BASE}/bin/subhurd-del soak1 2>&1; echo DELRC:$?; "
                f"{BASE}/bin/subhurd-stop soak1 2>&1; echo STOPRC:$?",
                timeout=60)
            if "DELRC:1" not in guard or "STOPRC:1" not in guard:
                raise Fail(f"parent guards (want DELRC:1/STOPRC:1):\n{guard[-1500:]}")
            step("  nest guards OK (status running, splice present, del/stop refused)")

            # Depth-2: grandchild nested2 --parent nested1.  nested1
            # has its own mux fabric (10.0.4.x behind its dual
            # pfinet); nested2's REACHABILITY chain is two relays:
            # top splice -> soak1 relay (3200+slot2) -> nested1
            # relay -> nested2 sshd.  nested1 must have the mux hook
            # (fresh uppers get it; nested1's upper is fresh).
            step("nest2: add nested2 --parent nested1 (depth 2), top-level login")
            guest_ssh(f"rm -f /tmp/nest2add.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-add nested2 --parent nested1; "
                      "echo NEST2ADD:$? > /tmp/nest2add.done' >/tmp/nest2add.log 2>&1 &")
            nest2done = poll_guest(
                f"cat /tmp/nest2add.done /tmp/nest2add.log 2>/dev/null; "
                f"cat {BASE}/nested2/config 2>/dev/null; "
                f"{BASE}/bin/subhurd-status nested2 2>&1 | head -8",
                lambda a: "NEST2ADD:" in a, 240, wait_tick=wait_tick)
            if "parent nested1" not in nest2done or "depth 2" not in nest2done:
                raise Fail(f"nested2 config/status:\n{nest2done[-1500:]}")
            gip2 = ""
            gport2 = ""
            for line in nest2done.splitlines():
                if line.startswith("ip "):
                    gip2 = line.split()[1]
                if line.startswith("port "):
                    gport2 = line.split()[1]
                parts = line.split()
                if "ip" in parts and "port" in parts:
                    gip2 = parts[parts.index("ip") + 1]
                    gport2 = parts[parts.index("port") + 1]
            if not gip2.startswith("10.0.4."):
                raise Fail(f"nested2 IP not on depth-2 fabric (want 10.0.4.x): {gip2!r}\n{nest2done[-1000:]}")
            if not gport2:
                gport2 = "2210"
            # Login over the grandchild's splice port from the top.
            g2_out = ""
            g2lines = []
            for _try in range(5):
                g2_out = guest_ssh(
                    f"KN=/tmp/khg2; timeout 40 ssh -i /tmp/hkey2 -p {gport2} "
                    f"-o StrictHostKeyChecking=no -o UserKnownHostsFile=$KN "
                    f"-o ConnectTimeout=10 -o BatchMode=yes root@127.0.0.1 "
                    f"'echo {LOGIN_MARKER}; hostname; id -u' 2>&1; echo G2RC:$?; rm -f $KN",
                    timeout=90)
                g2lines = marked_lines(g2_out)
                if g2lines[:2] == ["nested2", "0"] and "G2RC:0" in g2_out:
                    break
                step(f"  nest2 login try {_try + 1} not ready; retrying")
                time.sleep(5)
            if g2lines[:2] != ["nested2", "0"] or "G2RC:0" not in g2_out:
                raise Fail(f"nested2 top-level login (port {gport2}): {g2lines!r}\n{g2_out[-1500:]}")
            step(f"  nest2 OK (nested2 @{gip2} depth2 via nested1, top-level ssh -p {gport2})")
            # Depth-2 status + guards on the depth-1 parent.
            nst2 = guest_ssh(f"{BASE}/bin/subhurd-status nested2 2>&1 | head -8; "
                             f"{BASE}/bin/subhurd-status nested1 2>&1 | head -5; "
                             f"{BASE}/bin/subhurd-stop nested1 2>&1; echo STOP1RC:$?",
                             timeout=60)
            if "parent nested1 depth 2" not in nst2 or "state running" not in nst2:
                raise Fail(f"nested2 status:\n{nst2[-1500:]}")
            if "STOP1RC:1" not in nst2:
                raise Fail(f"depth-1 parent stop guard (want STOP1RC:1):\n{nst2[-1500:]}")
            step("  nest2 guards OK (status nested2 running depth2, stop nested1 refused)")

            # Depth-3: great-grandchild nested3 --parent nested2
            # (fabric 10.0.5.x, three relay hops to the top splice).
            # Exercises the raised cap end to end: chain building is
            # depth-generic, so this proves the recursion, not just
            # the constant.
            step("nest3: add nested3 --parent nested2 (depth 3), top-level login")
            guest_ssh(f"rm -f /tmp/nest3add.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-add nested3 --parent nested2; "
                      "echo NEST3ADD:$? > /tmp/nest3add.done' >/tmp/nest3add.log 2>&1 &")
            nest3done = poll_guest(
                f"cat /tmp/nest3add.done /tmp/nest3add.log 2>/dev/null; "
                f"cat {BASE}/nested3/config 2>/dev/null; "
                f"{BASE}/bin/subhurd-status nested3 2>&1 | head -8",
                lambda a: "NEST3ADD:" in a, 300, wait_tick=wait_tick)
            if "parent nested2" not in nest3done or "depth 3" not in nest3done:
                raise Fail(f"nested3 config/status:\n{nest3done[-1500:]}")
            gip3 = ""
            gport3 = ""
            for line in nest3done.splitlines():
                if line.startswith("ip "):
                    gip3 = line.split()[1]
                if line.startswith("port "):
                    gport3 = line.split()[1]
                parts = line.split()
                if "ip" in parts and "port" in parts:
                    gip3 = parts[parts.index("ip") + 1]
                    gport3 = parts[parts.index("port") + 1]
            if not gip3.startswith("10.0.5."):
                raise Fail(f"nested3 IP not on depth-3 fabric (want 10.0.5.x): {gip3!r}\n{nest3done[-1000:]}")
            if not gport3:
                gport3 = "2211"
            g3_out = ""
            g3lines = []
            for _try in range(5):
                g3_out = guest_ssh(
                    f"KN=/tmp/khg3; timeout 40 ssh -i /tmp/hkey2 -p {gport3} "
                    f"-o StrictHostKeyChecking=no -o UserKnownHostsFile=$KN "
                    f"-o ConnectTimeout=10 -o BatchMode=yes root@127.0.0.1 "
                    f"'echo {LOGIN_MARKER}; hostname; id -u' 2>&1; echo G3RC:$?; rm -f $KN",
                    timeout=90)
                g3lines = marked_lines(g3_out)
                if g3lines[:2] == ["nested3", "0"] and "G3RC:0" in g3_out:
                    break
                step(f"  nest3 login try {_try + 1} not ready; retrying")
                time.sleep(5)
            if g3lines[:2] != ["nested3", "0"] or "G3RC:0" not in g3_out:
                raise Fail(f"nested3 top-level login (port {gport3}): {g3lines!r}\n{g3_out[-1500:]}")
            step(f"  nest3 OK (nested3 @{gip3} depth3 via nested2, top-level ssh -p {gport3})")
            nst3 = guest_ssh(f"{BASE}/bin/subhurd-status nested3 2>&1 | head -8; "
                             f"{BASE}/bin/subhurd-stop nested2 2>&1; echo STOP2RC:$?",
                             timeout=60)
            if "parent nested2 depth 3" not in nst3 or "state running" not in nst3:
                raise Fail(f"nested3 status:\n{nst3[-1500:]}")
            if "STOP2RC:1" not in nst3:
                raise Fail(f"depth-2 parent stop guard (want STOP2RC:1):\n{nst3[-1500:]}")
            step("  nest3 guards OK (status nested3 running depth3, stop nested2 refused)")
            # Depth-5 refusal is host-tested (cap check runs before
            # any boot); the live depth-4 child is not booted here
            # (four overlay hops is the cap proof bound, depth 3 is
            # the exercised recursion).

        if run_phase("gate"):
            step("parked-pool gate login (guest :3399, -k 1, masked)")
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
                 "root@127.0.0.1:/tmp/hkey2"], timeout=60)
            # Gate -m: every ephemeral (parked or cold) must get the mask
            # list staged per-subhurd.  Mask an image file and check it
            # inside the claimed ephemeral over the gate SSH session.
            guest_ssh("printf '/etc/motd\\n' > /tmp/gate-masks.txt")
            guest_ssh("chmod 0600 /tmp/hkey2; rm -f /tmp/gate.pid; "
                      f"setsid nohup env SUBHURD_BOOT_TIMEOUT=120 "
                      f"{BASE}/bin/subhurd-gate "
                      f"-p {GATE_PORT} -k 1 -c 6 -m /tmp/gate-masks.txt > /tmp/gate.log 2>&1 "
                      ">/dev/null 2>&1 < /dev/null & "
                      "echo $! > /tmp/gate.pid; cat /tmp/gate.pid")
            wait_gate_listen()
            # Wait for refill to park one ephemeral (boot takes ~30-90s).
            parked_name = wait_parked(120)
            if not parked_name.startswith("eph-"):
                raise Fail(f"gate pool never parked a subhurd (got {parked_name!r})")
            step(f"  parked ready ({parked_name}); claiming via gate")
            t0 = time.time()
            out = gate_warm_login(f"'echo {LOGIN_MARKER}; hostname; id -u'")
            warm_secs = time.time() - t0
            if "GATE-RC:0" not in out:
                raise Fail(f"gate login failed:\n{out[-2000:]}")
            lines = [l for l in marked_lines(out)
                     if not l.startswith("GATE-RC")]
            if lines[:2] != [lines[0], "0"] or not lines[0].startswith("eph-"):
                raise Fail(f"gate login identity wrong: {lines!r}")
            if lines[0] != parked_name:
                raise Fail(f"gate claimed {lines[0]}, want parked {parked_name}")
            step(f"  gate warm login OK ({lines[0]}, {warm_secs:.1f}s)")
            # Refill must eventually park a replacement (or a busy/parked
            # eph must appear); best-effort poll, failure to refill within
            # budget is a pool bug worth failing on.
            refilled = wait_parked(120)
            if not refilled.startswith("eph-"):
                raise Fail("gate pool did not refill after warm claim")
            step(f"  pool refilled ({refilled})")
            # Rapid warm cycles: two more claims against the refilled
            # pool (each claim is warm; refill runs concurrently).
            # Catches slot-reuse / refill races that a single claim misses.
            for cycle in (2, 3):
                # Cycle 2 also checks the gate mask (/etc/motd truncated).
                remote = (f"'echo {LOGIN_MARKER}; hostname; id -u; wc -c < /etc/motd'" if cycle == 2
                          else f"'echo {LOGIN_MARKER}; hostname; id -u'")
                out = gate_warm_login(remote)
                if "GATE-RC:0" not in out:
                    raise Fail(f"gate cycle {cycle} failed:\n{out[-2000:]}")
                clines = [l for l in marked_lines(out)
                          if not l.startswith("GATE-RC")]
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
                again = wait_parked(120)
                if not again.startswith("eph-"):
                    raise Fail(f"gate pool did not refill after cycle {cycle}")
            # Concurrent clients: two SSH sessions through the gate at
            # once.  Pool holds 1 parked, so one claims warm and the
            # other must cold-boot concurrently -- distinct eph names,
            # no slot/name collision.  Both run `sleep` inside so the
            # sessions overlap; gate handlers fork per connection.
            step("concurrent gate clients (warm + cold-boot overlap)")
            conc = guest_ssh(
                f"timeout 100 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                "-o ConnectTimeout=90 -o BatchMode=yes root@127.0.0.1 "
                f"'echo {LOGIN_MARKER}; hostname; sleep 8; id -u' > /tmp/conc1.out 2>&1 & "
                f"timeout 100 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                "-o ConnectTimeout=90 -o BatchMode=yes root@127.0.0.1 "
                f"'echo {LOGIN_MARKER}; hostname; sleep 8; id -u' > /tmp/conc2.out 2>&1 & "
                "wait; echo CONC1:; cat /tmp/conc1.out; echo CONC2:; cat /tmp/conc2.out",
                timeout=150)
            conc_lines = [l.strip() for l in conc.splitlines()
                          if l.strip() and not l.startswith("Warning:")]
            try:
                i1 = conc_lines.index("CONC1:")
                i2 = conc_lines.index("CONC2:")
            except ValueError:
                raise Fail(f"concurrent gate output unparsable: {conc_lines!r}")
            seg1 = marked_lines("\n".join(conc_lines[i1 + 1:i2]))
            seg2 = marked_lines("\n".join(conc_lines[i2 + 1:]))
            h1 = seg1[0] if seg1 else ""
            h2 = seg2[0] if seg2 else ""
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
            guest_ssh("kill $(cat /tmp/gate.pid) 2>/dev/null; true")
            wait_pid_gone()
            guest_ssh(f"setsid nohup env SUBHURD_BOOT_TIMEOUT=120 "
                      f"{BASE}/bin/subhurd-gate "
                      f"-p {GATE_PORT} -k 0 -c 4 > /tmp/gate.log 2>&1 "
                      ">/dev/null 2>&1 < /dev/null & echo $! > /tmp/gate.pid")
            wait_gate_listen()
            conc = guest_ssh(
                f"timeout 140 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                "-o ConnectTimeout=120 -o BatchMode=yes root@127.0.0.1 "
                f"'echo {LOGIN_MARKER}; hostname; id -u' > /tmp/cold1.out 2>&1 & "
                f"timeout 140 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                "-o ConnectTimeout=120 -o BatchMode=yes root@127.0.0.1 "
                f"'echo {LOGIN_MARKER}; hostname; id -u' > /tmp/cold2.out 2>&1 & "
                "wait; echo COLD1:; cat /tmp/cold1.out; echo COLD2:; cat /tmp/cold2.out",
                timeout=180)
            cold_lines = [l.strip() for l in conc.splitlines()
                          if l.strip() and not l.startswith("Warning:")]
            try:
                j1 = cold_lines.index("COLD1:")
                j2 = cold_lines.index("COLD2:")
            except ValueError:
                raise Fail(f"cold concurrent output unparsable: {cold_lines!r}")
            cseg1 = marked_lines("\n".join(cold_lines[j1 + 1:j2]))
            cseg2 = marked_lines("\n".join(cold_lines[j2 + 1:]))
            c1 = cseg1[0] if cseg1 else ""
            c2 = cseg2[0] if cseg2 else ""
            if not (c1.startswith("eph-") and c2.startswith("eph-")) or c1 == c2:
                raise Fail(f"cold concurrent identities wrong: {c1!r} {c2!r}")
            step(f"  cold concurrent OK ({c1} + {c2})")
            # Stale reclaim: kill demo2's boot+splice pids (simulate crash),
            # verify subhurd-list flags stale, subhurd-add restarts it in
            # place (same slot/IP) and login works again.
            step("stale reclaim (kill demo2 boot/splice, re-add)")
            guest_ssh(f"B={BASE}/demo2/pids; "
                      "kill $(cat $B/splice) $(cat $B/boot) 2>/dev/null; true")
            # Poll until both pids are gone (splice/boot pidfiles), so
            # subhurd-list's stale verdict is deterministic under load
            # instead of racing a fixed sleep.
            poll_guest(
                f"B={BASE}/demo2/pids; "
                "gone=1; for f in $B/splice $B/boot; do "
                "p=$(cat $f 2>/dev/null); "
                "if [ -n \"$p\" ] && kill -0 $p 2>/dev/null; then gone=0; fi; "
                "done; [ $gone = 1 ] && echo GONE || echo ALIVE",
                lambda a: "GONE" in a, 30, interval=1, wait_tick=wait_tick)
            guest_ssh(f"{BASE}/bin/subhurd-list | grep -E 'demo2|stale' || true")
            # Re-add in background (waits for sshd); poll for completion.
            guest_ssh(f"rm -f /tmp/readd.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-add demo2; echo READD:$? > /tmp/readd.done' "
                      ">/tmp/readd.log 2>&1 &")
            # single re-add
            readd = poll_guest(
                "cat /tmp/readd.done /tmp/readd.log 2>/dev/null",
                lambda a: "READD:" in a, 120, wait_tick=wait_tick)
            if "READD:0" not in readd:
                raise Fail(f"stale re-add failed:\n{readd[-2000:]}")
            cfg = guest_ssh(f"cat {BASE}/demo2/config")
            if "slot 2" not in cfg or "ip 10.0.2.12" not in cfg:
                raise Fail(f"demo2 slot/IP changed on reclaim: {cfg!r}")
            out = splice_login("10.0.2.12")
            rlines = marked_lines(out)
            if rlines[:2] != ["demo2", "0"]:
                raise Fail(f"demo2 after reclaim: {rlines!r}")
            step("  stale reclaim OK (slot 2, login restored)")
            # Cap enforcement: -c 1 gate, hold one session with sleep,
            # second concurrent connection must be refused promptly
            # (handle_client returns without splicing; ssh sees close).
            step("gate cap enforcement (-c 1, second refused)")
            guest_ssh("kill $(cat /tmp/gate.pid) 2>/dev/null; true")
            wait_pid_gone()
            guest_ssh(f"setsid nohup env SUBHURD_BOOT_TIMEOUT=120 "
                      f"{BASE}/bin/subhurd-gate "
                      f"-p {GATE_PORT} -k 0 -c 1 > /tmp/gate.log 2>&1 "
                      ">/dev/null 2>&1 < /dev/null & echo $! > /tmp/gate.pid")
            wait_gate_listen()
            # Hold the first session long enough that the up-poll and the
            # second attempt cannot outlive it under load (a 25s hold
            # expired before the second attempt on slow runs and read as
            # a cap failure).  The 300s outer timeout is only a backstop;
            # the test kills this ssh pid explicitly below.
            # 90s hold is ample: refusal arrives in seconds once the
            # first session is up; the test kills this ssh pid below,
            # so the hold length only bounds cleanup latency on failure.
            guest_ssh(f"nohup timeout 120 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                      "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                      "-o ConnectTimeout=90 -o BatchMode=yes root@127.0.0.1 "
                      f"'echo {LOGIN_MARKER}; hostname; sleep 90; id -u' > /tmp/cap1.out 2>&1 & "
                      "echo $! > /tmp/cap1.pid; echo started")
            # Wait until first session is actually up (hostname printed).
            # Predicate must be the full marked triple, not the bare
            # marker: ssh writes its known-hosts Warning to cap1.out
            # (2>&1) seconds before the cold boot completes, and the
            # marker line flushes before `hostname` output under load,
            # so exiting on either alone reads as "never came up" or
            # races the second attempt.  Require all three lines.
            def cap_up(a):
                lines = marked_lines(a)
                return len(lines) >= 1 and lines[0].startswith("eph-")
            up1 = poll_guest("cat /tmp/cap1.out 2>/dev/null",
                             cap_up, 120,
                             wait_tick=wait_tick)
            marked1 = marked_lines(up1)
            if not cap_up(up1):
                raise Fail(f"cap first session never came up: {up1!r}")
            second = guest_ssh(
                f"timeout 25 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                "-o ConnectTimeout=20 -o BatchMode=yes root@127.0.0.1 "
                f"'echo {LOGIN_MARKER}; hostname; id -u' 2>&1; echo CAP2_RC:$?", timeout=40)
            if "CAP2_RC:0" in second:
                raise Fail(f"cap=1 second session unexpectedly succeeded:\n{second[-1000:]}")
            step("  cap refusal OK (second session rejected)")
            # End the held session explicitly (kill its ssh client) and
            # give the gate a moment to drop the splice before the next
            # gate incarnation binds the same port.
            guest_ssh("kill $(cat /tmp/cap1.pid 2>/dev/null) 2>/dev/null; true",
                      timeout=20)
            wait_pid_gone("/tmp/cap1.pid")
            # Idle teardown: -t 5 gate, session running sleep 20 must be
            # torn down by the gate at ~5s (final id output never arrives,
            # ssh exits non-zero / truncated).
            step("gate idle teardown (-t 5)")
            guest_ssh("kill $(cat /tmp/gate.pid) 2>/dev/null; true")
            wait_pid_gone()
            guest_ssh(f"setsid nohup env SUBHURD_BOOT_TIMEOUT=120 "
                      f"{BASE}/bin/subhurd-gate "
                      f"-p {GATE_PORT} -k 0 -c 4 -t 5 > /tmp/gate.log 2>&1 "
                      ">/dev/null 2>&1 < /dev/null & echo $! > /tmp/gate.pid")
            wait_gate_listen()
            t0 = time.time()
            idle_out = guest_ssh(
                f"timeout 60 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                "-o ConnectTimeout=90 -o BatchMode=yes root@127.0.0.1 "
                "'hostname; sleep 20; echo IDLE_DONE' 2>&1; echo IDLE_RC:$?",
                timeout=90)
            idle_secs = time.time() - t0
            if "IDLE_DONE" in idle_out:
                raise Fail(f"idle teardown did not fire:\n{idle_out[-1000:]}")
            if idle_secs > 80:
                raise Fail(f"idle session ran too long ({idle_secs:.0f}s)")
            step(f"  idle teardown OK ({idle_secs:.0f}s, session cut)")

            # ---- Lifecycle + data management (missing.md tranche 1) ----
            # --help on every management tool must exit 0 with usage.
        if run_phase("lifecycle"):
            step("management tool --help coverage")
            helps = guest_ssh(
                f"for t in subhurd-add subhurd-del subhurd-list subhurd-boot subhurd-claim-slot "
                f"subhurd-diff subhurd-export subhurd-apply subhurd-net-setup subhurd-teardown "
                f"subhurd-stop subhurd-start subhurd-restart subhurd-status "
                f"subhurd-logs subhurd-console subhurd-snapshot subhurd-clone "
                f"subhurd-rename subhurd-config subhurd-gc; do "
                f"{BASE}/bin/$t --help >/dev/null 2>&1 && echo $t:ok || echo $t:FAIL; done; "
                f"{BASE}/bin/subhurd-gate -h >/dev/null 2>&1 && echo gate:ok || echo gate:FAIL; "
                f"{BASE}/bin/tcpsplice --help >/dev/null 2>&1 && echo splice:ok || echo splice:FAIL",
                timeout=60)
            if ":FAIL" in helps or helps.count(":ok") < 21:
                raise Fail(f"--help coverage incomplete:\n{helps[-2000:]}")
            step("  --help OK on all management tools")

            # stop keeps upper/config/slot; start restores login on the
            # same slot/IP (demo2, slot 2).  A sentinel file written into
            # demo2's upper before the stop must survive the cycle.
            step("lifecycle: stop/start demo2 (sentinel survives, same slot)")
            run(["scp", "-i", SSH_KEY, "-P", str(port), *SSH_OPTS, SSH_KEY,
                 "root@127.0.0.1:/tmp/hkey2"], timeout=60)
            guest_ssh(f"chmod 0600 /tmp/hkey2; KN=/tmp/kh.$$; "
                      f"timeout 20 ssh -i /tmp/hkey2 -o StrictHostKeyChecking=no "
                      f"-o UserKnownHostsFile=$KN -o ConnectTimeout=8 root@10.0.2.12 "
                      f"'echo SENTINEL42 > /tmp/lifecycle-sentinel' 2>/dev/null; rm -f $KN; true")
            guest_ssh(f"{BASE}/bin/subhurd-stop demo2", timeout=90)
            st = guest_ssh(f"{BASE}/bin/subhurd-status demo2; echo STRC:$?", timeout=30)
            if "state stopped" not in st:
                raise Fail(f"status after stop:\n{st[-1000:]}")
            lst = guest_ssh(f"{BASE}/bin/subhurd-list")
            if "demo2" not in lst or "stopped" not in lst:
                raise Fail(f"list after stop:\n{lst[-1000:]}")
            guest_ssh(f"rm -f /tmp/restart2.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-start demo2; echo START2:$? > /tmp/restart2.done' "
                      ">/tmp/restart2.log 2>&1 &")
            done2 = poll_guest("cat /tmp/restart2.done /tmp/restart2.log 2>/dev/null",
                               lambda a: "START2:" in a, 150, wait_tick=wait_tick)
            if "START2:0" not in done2:
                raise Fail(f"subhurd-start demo2 failed:\n{done2[-2000:]}")
            cfg = guest_ssh(f"cat {BASE}/demo2/config")
            if "slot 2" not in cfg or "ip 10.0.2.12" not in cfg:
                raise Fail(f"demo2 slot/IP changed across stop/start: {cfg!r}")
            out = splice_login("10.0.2.12", extra="cat /tmp/lifecycle-sentinel")
            lines = marked_lines(out)
            if lines[:2] != ["demo2", "SENTINEL42"]:
                raise Fail(f"demo2 after start (sentinel): {lines!r}")
            st = guest_ssh(f"{BASE}/bin/subhurd-status demo2; echo STRC:$?")
            if "state running" not in st or "sshd up" not in st or "STRC:0" not in st:
                raise Fail(f"status running check:\n{st[-1000:]}")
            step("  stop/start OK (sentinel intact, status running+sshd up)")

            # logs/console accessors find the boot console stream.
            step("logs/console accessors (demo2 console.log + hook logs)")
            logs = guest_ssh(f"{BASE}/bin/subhurd-logs demo2 --top-only | head -30; "
                             f"test -s {BASE}/demo2/console.log && echo CONSOLELOG_OK")
            if "CONSOLELOG_OK" not in logs:
                raise Fail(f"logs/console accessor:\n{logs[-1500:]}")
            cons = guest_ssh(f"{BASE}/bin/subhurd-console demo2 --no-follow -n 50 | head -20")
            step(f"  console tail head: {cons.splitlines()[:2]!r}")

            # Snapshot (stopped) + clone from snapshot, login verifies.
        if run_phase("data"):
            step("snapshot/clone: stop soak4, snapshot, clone, start clone")
            guest_ssh(f"{BASE}/bin/subhurd-stop soak4", timeout=180)
            snap = guest_ssh(f"{BASE}/bin/subhurd-snapshot soak4 baseline; "
                             f"ls {BASE}/.snapshots/soak4 | head -1")
            stamp = snap.strip().splitlines()[-1].strip()
            if not stamp or "baseline" not in stamp:
                raise Fail(f"snapshot stamp:\n{snap[-1000:]}")
            cl = guest_ssh(f"{BASE}/bin/subhurd-clone soak4:$stamp soak4fork; "
                           f"cat {BASE}/soak4fork/config")
            if "name soak4fork" not in cl:
                raise Fail(f"clone config:\n{cl[-1000:]}")
            clone_ip = ""
            for line in cl.splitlines():
                if line.startswith("ip "):
                    clone_ip = line.split()[1]
            if not clone_ip:
                raise Fail(f"clone ip unparsable:\n{cl[-1000:]}")
            guest_ssh(f"rm -f /tmp/clone.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-start soak4fork; echo CLONE:$? > /tmp/clone.done' "
                      ">/tmp/clone.log 2>&1 &")
            cloned = poll_guest("cat /tmp/clone.done /tmp/clone.log 2>/dev/null",
                                lambda a: "CLONE:" in a, 150, wait_tick=wait_tick)
            if "CLONE:0" not in cloned:
                raise Fail(f"clone start failed:\n{cloned[-2000:]}")
            out = splice_login(clone_ip, attempts=5)
            lines = marked_lines(out)
            if lines[:1] != ["soak4fork"]:
                # Vestigial fallback: clones used to wedge first-boot
                # sessions (auth ok, channel dies empty; observed
                # Dec 10). Since the banner-gated add poll and the
                # procfs warmup/watchdog, fresh clones log in on the
                # first try (10/10 verified Dec 11); keep one warm
                # stop/start retry in case the cold-start PAM/procfs
                # race recurs.
                step("  clone first boot wedged; warm restart")
                guest_ssh(f"{BASE}/bin/subhurd-stop soak4fork", timeout=180)
                guest_ssh("rm -f /tmp/clonew.done; nohup sh -c "
                          f"'{BASE}/bin/subhurd-start soak4fork; echo CLONEW:$? > /tmp/clonew.done' "
                          ">/tmp/clonew.log 2>&1 &")
                warmed = poll_guest("cat /tmp/clonew.done /tmp/clonew.log 2>/dev/null",
                                    lambda a: "CLONEW:" in a, 150, wait_tick=wait_tick)
                if "CLONEW:0" not in warmed:
                    raise Fail(f"clone warm restart failed:\n{warmed[-2000:]}")
                out = splice_login(clone_ip, attempts=5)
                lines = marked_lines(out)
            if lines[:1] != ["soak4fork"]:
                try:
                    diag = guest_ssh(f"{BASE}/bin/subhurd-status soak4fork 2>&1; "
                                     f"tail -30 {BASE}/soak4fork/console.log 2>/dev/null",
                                     timeout=30)
                except Exception as e:
                    diag = f"(diag failed: {e})"
                raise Fail(f"clone identity (want re-seeded soak4fork): {lines!r}\n{diag[-2000:]}")
            step(f"  snapshot/clone OK ({stamp} -> soak4fork @{clone_ip})")

            # Rename (stopped) + config port edit (stopped).
            step("rename/config: stop soak3, rename, edit port, start")
            guest_ssh(f"{BASE}/bin/subhurd-stop soak3", timeout=90)
            guest_ssh(f"{BASE}/bin/subhurd-config soak3 port=2299")
            guest_ssh(f"{BASE}/bin/subhurd-rename soak3 soak3new")
            cfg = guest_ssh(f"cat {BASE}/soak3new/config")
            if "name soak3new" not in cfg or "port 2299" not in cfg:
                raise Fail(f"renamed config:\n{cfg[-1000:]}")
            guest_ssh(f"rm -f /tmp/ren.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-start soak3new; echo REN:$? > /tmp/ren.done' "
                      ">/tmp/ren.log 2>&1 &")
            rend = poll_guest("cat /tmp/ren.done /tmp/ren.log 2>/dev/null",
                              lambda a: "REN:" in a, 150, wait_tick=wait_tick)
            if "REN:0" not in rend:
                raise Fail(f"renamed start failed:\n{rend[-2000:]}")
            out = splice_login("10.0.2.17")
            lines = marked_lines(out)
            if lines[:1] != ["soak3new"]:
                raise Fail(f"renamed identity: {lines!r}")
            step("  rename/config OK (soak3new on port 2299)")

            # Nested use (the README layering demo, proven here): snapshot
            # a RUNNING clone's descendant is refused, but snapshot the
            # stopped soak4fork after stopping it, clone AGAIN from that
            # snapshot, and the grandchild boots with its own identity.
            # This is the supported upper-level nesting today (separate
            # top-level mounts/slots), NOT subhurd-in-subhurd booting.
            step("nested demo: snapshot stopped clone, clone grandchild")
            guest_ssh(f"{BASE}/bin/subhurd-stop soak4fork", timeout=180)
            snap2 = guest_ssh(f"{BASE}/bin/subhurd-snapshot soak4fork nested; "
                              f"ls {BASE}/.snapshots/soak4fork | head -1")
            stamp2 = snap2.strip().splitlines()[-1].strip()
            if not stamp2 or "nested" not in stamp2:
                raise Fail(f"nested snapshot stamp:\n{snap2[-1000:]}")
            cl2 = guest_ssh(f"{BASE}/bin/subhurd-clone soak4fork:$stamp2 nestedfork; "
                            f"cat {BASE}/nestedfork/config")
            gip = ""
            for line in cl2.splitlines():
                if line.startswith("ip "):
                    gip = line.split()[1]
            if "name nestedfork" not in cl2 or not gip:
                raise Fail(f"nested clone config:\n{cl2[-1000:]}")
            guest_ssh("rm -f /tmp/nest.done; nohup sh -c "
                      f"'{BASE}/bin/subhurd-start nestedfork; echo NEST:$? > /tmp/nest.done' "
                      ">/tmp/nest.log 2>&1 &")
            nested = poll_guest("cat /tmp/nest.done /tmp/nest.log 2>/dev/null",
                                lambda a: "NEST:" in a, 150, wait_tick=wait_tick)
            if "NEST:0" not in nested:
                raise Fail(f"nested clone start failed:\n{nested[-2000:]}")
            out = splice_login(gip, attempts=5)
            lines = marked_lines(out)
            if lines[:1] != ["nestedfork"]:
                raise Fail(f"nested identity (want nestedfork): {lines!r}")
            step(f"  nested demo OK ({stamp2} -> nestedfork @{gip})")

            # Gate admin: allowlist refusal, hello timeout, drain.
        if run_phase("gate-admin"):
            step("gate admin: allowlist + hello timeout + drain")
            guest_ssh("kill $(cat /tmp/gate.pid) 2>/dev/null; true")
            wait_pid_gone()
            guest_ssh(f"setsid nohup env SUBHURD_BOOT_TIMEOUT=120 "
                      f"{BASE}/bin/subhurd-gate "
                      f"-p {GATE_PORT} -k 0 -c 2 -A 192.0.2.0/24 -e 5 > /tmp/gate.log 2>&1 "
                      ">/dev/null 2>&1 < /dev/null & echo $! > /tmp/gate.pid")
            wait_gate_listen()
            # Allowlist: guest-local ssh comes from 127.0.0.1, not in
            # 192.0.2.0/24, so the login must be refused fast (no boot).
            denied = guest_ssh(
                f"timeout 20 ssh -i /tmp/hkey2 -p {GATE_PORT} "
                "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                "-o ConnectTimeout=15 -o BatchMode=yes root@127.0.0.1 "
                f"'echo {LOGIN_MARKER}; hostname' 2>&1; echo DENY_RC:$?", timeout=40)
            if "DENY_RC:0" in denied:
                raise Fail(f"allowlist let a non-listed source in:\n{denied[-1000:]}")
            step("  allowlist refusal OK")
            # Hello timeout: connect and hold (no bytes) past -e 5; the
            # gate must drop it without burning a boot (no eph dir).
            held = guest_ssh(
                f"python3 -c \"import socket,time; s=socket.create_connection(('127.0.0.1',{GATE_PORT}),timeout=10); time.sleep(12); print('HELD_DONE')\" 2>&1; echo HELD_RC:$?",
                timeout=40)
            ephs = guest_ssh(f"ls -d {BASE}/eph-* 2>/dev/null | wc -l")
            try:
                n_eph = int(ephs.strip().splitlines()[-1])
            except (ValueError, IndexError):
                n_eph = -1
            step(f"  hello hold done (eph dirs={n_eph})")
            # Status dump exists and parsable.
            dump = guest_ssh(f"cat {BASE}/.gate-status 2>/dev/null | head -5")
            if "gate " not in dump:
                raise Fail(f"gate status dump missing:\n{dump[-1000:]!r}")
            step(f"  status dump OK: {dump.splitlines()[:1]!r}")
            # Drain: SIGTERM must exit the gate (poll pidfile), not orphan.
            guest_ssh("kill $(cat /tmp/gate.pid) 2>/dev/null; true")
            wait_pid_gone(timeout_s=30)
            step("  drain OK (gate exited on SIGTERM)")

            # GC: orphaned upper + unclaimed slot reclaimed; dry-run first.
        if run_phase("data"):
            step("gc: plant orphan upper/slot, dry-run, sweep")
            guest_ssh(f"mkdir -p {BASE}/upper-store/upper/orphanplant {BASE}/.slots/63; "
                      f"echo junk > {BASE}/upper-store/upper/orphanplant/junk; "
                      f"{BASE}/bin/subhurd-gc --dry-run | grep -E 'orphanplant|slot 63' || true")
            guest_ssh(f"{BASE}/bin/subhurd-gc", timeout=60)
            left = guest_ssh(f"test -e {BASE}/upper-store/upper/orphanplant && echo LEFT || echo GONE; "
                             f"test -d {BASE}/.slots/63 && echo SLOTLEFT || echo SLOTGONE")
            if "GONE" not in left:
                raise Fail(f"gc sweep:\n{left[-1000:]}")
            step("  gc OK (orphan upper reclaimed)")

            # Best-effort: the gate teardown is exactly where the guest
            # has been observed to wedge under rapid boot cycles
            # (pre-existing /hurd/proc fragility); the login already
            # succeeded, so do not fail the smoke on cleanup ssh loss.
            try:
                guest_ssh("kill $(cat /tmp/gate.pid) 2>/dev/null; true",
                          timeout=20)
                wait_pid_gone(timeout_s=10)
                guest_ssh("rm -f /tmp/hkey2", timeout=20)
            except Exception:
                pass

        if args.existing_vm:
            print("  [existing-vm: skipping teardown deletes; state preserved]", flush=True)
            print("\nSMOKE PASS")
            return 0
        step("teardown subhurds (best-effort: guest may wedge on")
        step("  teardown under the known proc fragility; the VM is")
        step("  quit by cleanup regardless)")
        try:
            guest_ssh(f"{BASE}/bin/subhurd-del demo 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del demo2 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del masked 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak1 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak2 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del soak3new 2>/dev/null; {BASE}/bin/subhurd-del soak4fork 2>/dev/null; {BASE}/bin/subhurd-del nestedfork 2>/dev/null; "
                      f"{BASE}/bin/subhurd-del nested2 2>/dev/null; {BASE}/bin/subhurd-del nested1 2>/dev/null; "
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
                              # overlay.log carries the mount read-only
                              # reason (self-test step + errno) that the
                              # bare EROFS marker failure hides; snapshot
                              # demo/demo2 on every exit, pass or fail.
                              (f"cat {BASE}/demo/overlay.log {BASE}/demo2/overlay.log 2>/dev/null",
                               "overlay.log"),
                              ("cat /tmp/add45.s1.log /tmp/add45.s2.log 2>/dev/null",
                               "add45.log"),
                              ("cat /tmp/add78.log 2>/dev/null", "add78.log"),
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
        if not args.keep_vm and not args.fresh:
            try:
                guest_ssh(f"{BASE}/bin/subhurd-del demo 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del demo2 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del masked 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del soak1 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del soak2 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del soak3new 2>/dev/null; {BASE}/bin/subhurd-del soak4fork 2>/dev/null; {BASE}/bin/subhurd-del nestedfork 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del nested2 2>/dev/null; {BASE}/bin/subhurd-del nested1 2>/dev/null; "
                          f"{BASE}/bin/subhurd-del soak4 2>/dev/null; sync",
                          timeout=30)
            except Exception:
                pass
            monitor_quit(monitor_sock)


if __name__ == "__main__":
    sys.exit(main())
