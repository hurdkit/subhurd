#!/bin/bash
# Host tests for the lifecycle/data shell tools over a temp
# SUBHURD_BASE/STORE: name validation, config editing, snapshot
# refusal while running, clone/rename/gc state moves, list state
# derivation, and --help coverage.  No Hurd needed: the tools under
# test are pure filesystem/pidfile logic here (teardown is stubbed
# via a fake $BASE/bin that records its argv instead of killing).
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
FAILURES=0
check () { # cond-desc...
  if [ "$1" = ok ]; then
    shift
  else
    shift
    echo "FAIL: $*"
    FAILURES=$((FAILURES + 1))
  fi
}
expect_rc () { # want desc cmd...
  want=$1; desc=$2; shift 2
  "$@" >/dev/null 2>&1
  rc=$?
  if [ "$rc" = "$want" ]; then echo "ok: $desc"; else echo "FAIL: $desc (rc=$rc want $want)"; FAILURES=$((FAILURES + 1)); fi
}

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
export SUBHURD_BASE=$T/base SUBHURD_UPPER_STORE=$T/store SUBHURD_OVERLAY_MNT=$T/mnt
STORE=$SUBHURD_UPPER_STORE
mkdir -p "$SUBHURD_BASE/bin" "$SUBHURD_BASE/.slots" "$STORE/upper" "$STORE/work" "$T/mnt"

# Stub teardown: record argv, exit 0 (stop/start are tested for
# their state-marker logic, not the Hurd kill order).
cat > "$SUBHURD_BASE/bin/subhurd-teardown" <<'EOS'
#!/bin/sh
echo "$@" >> "$SUBHURD_TEARDOWN_LOG"
exit 0
EOS
export SUBHURD_TEARDOWN_LOG=$T/teardown.log
: > "$SUBHURD_TEARDOWN_LOG"
cp "$ROOT/lib/subhurd-lib.sh" "$SUBHURD_BASE/bin/subhurd-lib.sh"
cp "$ROOT/tools/subhurd-claim-slot" "$SUBHURD_BASE/bin/subhurd-claim-slot"
chmod +x "$SUBHURD_BASE/bin/subhurd-claim-slot"
chmod +x "$SUBHURD_BASE/bin/subhurd-teardown"
cp "$ROOT/tools/subhurd-teardown" "$SUBHURD_BASE/bin/subhurd-teardown.real" 2>/dev/null || true
# Lifecycle tools call $BASE/bin/subhurd-teardown; the stub above
# is in place.  Other tools are invoked by absolute path.

mksub () { # name slot ip port upper-content
  mkdir -p "$SUBHURD_BASE/$1/pids" "$STORE/upper/$1/etc" "$STORE/work/$1"
  printf 'name %s\nslot %s\nip %s\nmux eth0m/%s\nport %s\nmode persistent\ncreated 1\n' \
    "$1" "$2" "$3" "$2" "$4" > "$SUBHURD_BASE/$1/config"
  mkdir -p "$SUBHURD_BASE/.slots/$2"
  printf '%s\n' "$5" > "$STORE/upper/$1/etc/hostname"
  printf 'marker-%s\n' "$1" > "$STORE/upper/$1/etc/subhurd-id"
  echo $$ > "$SUBHURD_BASE/$1/pids/boot"
}
mkdead () { # name: boot pid dead
  mkdir -p "$SUBHURD_BASE/$1/pids"
  echo 999999 > "$SUBHURD_BASE/$1/pids/boot"
}

# --- --help coverage: every script exits 0 -------------------------
for s in subhurd-add subhurd-del subhurd-list subhurd-boot subhurd-diff \
         subhurd-export subhurd-apply \
         subhurd-net-setup subhurd-teardown subhurd-stop subhurd-start \
         subhurd-restart subhurd-status subhurd-top subhurd-logs subhurd-console \
         subhurd-snapshot subhurd-clone subhurd-rename subhurd-config subhurd-gc; do
  bash "$ROOT/tools/$s" --help >/dev/null 2>&1
  rc=$?
  if [ $rc -eq 0 ]; then echo "ok: $s --help"; else echo "FAIL: $s --help rc=$rc"; FAILURES=$((FAILURES + 1)); fi
done

# --- name validation -------------------------------------------------
mksub demo 1 10.0.2.11 23901 demo-host
expect_rc 2 "status bad NAME traversal" bash "$ROOT/tools/subhurd-status" '../etc'
expect_rc 2 "stop bad NAME" bash "$ROOT/tools/subhurd-stop" 'a/b'
expect_rc 1 "status missing NAME" bash "$ROOT/tools/subhurd-status" nosuch
expect_rc 1 "rename missing OLD" bash "$ROOT/tools/subhurd-rename" nosuch x
expect_rc 2 "clone bad NEWNAME" bash "$ROOT/tools/subhurd-clone" demo 'Bad Name'

# --- status/list state derivation ------------------------------------
out=$(bash "$ROOT/tools/subhurd-status" demo)
case "$out" in *state\ degraded*) echo "ok: status live boot + no sshd = degraded";; *) echo "FAIL: status degraded: $out"; FAILURES=$((FAILURES+1));; esac
bash "$ROOT/tools/subhurd-status" demo >/dev/null 2>&1; rc=$?
[ $rc -ne 0 ] && echo "ok: status degraded exits nonzero" || { echo "FAIL: status degraded rc=0"; FAILURES=$((FAILURES+1)); }

echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
out=$(bash "$ROOT/tools/subhurd-status" demo)
case "$out" in *state\ stale*) echo "ok: dead boot = stale";; *) echo "FAIL: stale: $out"; FAILURES=$((FAILURES+1));; esac

# splice-alone must not read running in list
echo $$ > "$SUBHURD_BASE/demo/pids/splice"
out=$(bash "$ROOT/tools/subhurd-list")
case "$out" in *"demo"*stale*) echo "ok: list splice-alone = stale";; *) echo "FAIL: list splice-alone: $out"; FAILURES=$((FAILURES+1));; esac

# --- top tool refusals + status Phase 1 fields -----------------------
expect_rc 1 "top missing NAME" bash "$ROOT/tools/subhurd-top" nosuch
expect_rc 2 "top bad NAME" bash "$ROOT/tools/subhurd-top" '../etc'
expect_rc 2 "top refuses eph" bash "$ROOT/tools/subhurd-top" eph-x
out=$(bash "$ROOT/tools/subhurd-status" demo)
case "$out" in *"quota-kib "*) echo "ok: status quota-kib field";; *) echo "FAIL: status quota: $out"; FAILURES=$((FAILURES+1));; esac
case "$out" in *"pids boot "*) echo "ok: status pids field";; *) echo "FAIL: status pids: $out"; FAILURES=$((FAILURES+1));; esac
case "$out" in *"age-s "*) echo "ok: status age-s field";; *) echo "FAIL: status age: $out"; FAILURES=$((FAILURES+1));; esac

# --- top ns-socket path (patch 0003): stub helper + socket ----------
# Stub helper: --ns prints hurd-long-shaped rows, rc 0; pid form rc 1
# (simulates namespace-boot ESRCH).  Socket existence gates the path.
cat > "$SUBHURD_BASE/bin/subhurd-proc-list" <<'EOS'
#!/bin/sh
if [ "$1" = "--ns" ]; then
  printf 'PID TH UID PPID PGRP SESS NTH\n'
  printf '  1 1 0 0 1 1 1 100KiB 200KiB 0.0%% 0:00.01 0:00.00 /hurd/init\n'
  exit 0
fi
exit 1
EOS
chmod +x "$SUBHURD_BASE/bin/subhurd-proc-list"
echo $$ > "$SUBHURD_BASE/demo/pids/boot"
# No socket yet: top must NOT take the ns path (helper --ns gated).
out=$(bash "$ROOT/tools/subhurd-top" demo 2>/dev/null); rc=$?
case "$out" in *"(via ns"*) echo "FAIL: top ns without socket: $out"; FAILURES=$((FAILURES+1));; *) echo "ok: top ns gated on socket existence";; esac
# With a socket present: ns path taken despite pid-form failure.
python3 -c "import socket,os; s=socket.socket(socket.AF_UNIX); s.bind('$SUBHURD_BASE/demo/pids/proc-ns.sock'); s.close()" 2>/dev/null || touch "$SUBHURD_BASE/demo/pids/proc-ns.sock"
out=$(bash "$ROOT/tools/subhurd-top" demo 2>/dev/null); rc=$?
case "$out" in *"(via ns"*) echo "ok: top via ns with socket present";; *) echo "FAIL: top via ns: rc=$rc $out"; FAILURES=$((FAILURES+1));; esac
case "$out" in *"/hurd/init"*) echo "ok: top ns prints helper rows";; *) echo "FAIL: top ns rows: $out"; FAILURES=$((FAILURES+1));; esac
rm -f "$SUBHURD_BASE/demo/pids/proc-ns.sock"
# Dead boot + garbage pidfile must not block the ns path either.
echo garbage > "$SUBHURD_BASE/demo/pids/boot"
python3 -c "import socket; s=socket.socket(socket.AF_UNIX); s.bind('$SUBHURD_BASE/demo/pids/proc-ns.sock'); s.close()" 2>/dev/null || touch "$SUBHURD_BASE/demo/pids/proc-ns.sock"
out=$(bash "$ROOT/tools/subhurd-top" demo 2>/dev/null); rc=$?
case "$out" in *"(via ns"*) echo "ok: top ns despite garbage boot pidfile";; *) echo "FAIL: top ns garbage pid: rc=$rc $out"; FAILURES=$((FAILURES+1));; esac
rm -f "$SUBHURD_BASE/demo/pids/proc-ns.sock" "$SUBHURD_BASE/bin/subhurd-proc-list"

# Proc flavour helper (production lib): hkproc/stock pass through,
# garbage/missing latch unknown (the safe gate value).
mkdir -p "$T/mnt/flav/etc"
printf 'hkproc\n' > "$T/mnt/flav/etc/subhurd-proc"
[ "$(SUBHURD_BASE=$T/base SUBHURD_OVERLAY_MNT=$T/mnt bash -c '. "$1/lib/subhurd-lib.sh" >/dev/null 2>&1; subhurd_proc_flavour "$2" flav' _ "$ROOT" "$T/mnt")" = hkproc ] \
  && echo "ok: flavour helper hkproc" || { echo "FAIL: flavour helper hkproc"; FAILURES=$((FAILURES+1)); }
printf 'stock\r\n' > "$T/mnt/flav/etc/subhurd-proc"
[ "$(SUBHURD_BASE=$T/base SUBHURD_OVERLAY_MNT=$T/mnt bash -c '. "$1/lib/subhurd-lib.sh" >/dev/null 2>&1; subhurd_proc_flavour "$2" flav' _ "$ROOT" "$T/mnt")" = stock ] \
  && echo "ok: flavour helper stock (CR stripped)" || { echo "FAIL: flavour helper stock"; FAILURES=$((FAILURES+1)); }
printf 'bogus\n' > "$T/mnt/flav/etc/subhurd-proc"
[ "$(SUBHURD_BASE=$T/base SUBHURD_OVERLAY_MNT=$T/mnt bash -c '. "$1/lib/subhurd-lib.sh" >/dev/null 2>&1; subhurd_proc_flavour "$2" flav' _ "$ROOT" "$T/mnt")" = unknown ] \
  && echo "ok: flavour helper garbage = unknown" || { echo "FAIL: flavour garbage"; FAILURES=$((FAILURES+1)); }
rm -f "$T/mnt/flav/etc/subhurd-proc"
[ "$(SUBHURD_BASE=$T/base SUBHURD_OVERLAY_MNT=$T/mnt bash -c '. "$1/lib/subhurd-lib.sh" >/dev/null 2>&1; subhurd_proc_flavour "$2" flav' _ "$ROOT" "$T/mnt")" = unknown ] \
  && echo "ok: flavour helper missing = unknown" || { echo "FAIL: flavour missing"; FAILURES=$((FAILURES+1)); }

# --- stop writes marker; start clears it (stubbed add) ---------------
echo $$ > "$SUBHURD_BASE/demo/pids/boot"
bash "$ROOT/tools/subhurd-stop" demo >/dev/null
[ -f "$SUBHURD_BASE/demo/stopped" ] && echo "ok: stop writes marker" || { echo "FAIL: stop marker"; FAILURES=$((FAILURES+1)); }
grep -q -- "--keep-upper" "$SUBHURD_TEARDOWN_LOG" && echo "ok: stop passes --keep-upper" || { echo "FAIL: stop keep-upper"; FAILURES=$((FAILURES+1)); }
# The stub teardown does not kill the pid (real teardown does);
# simulate the kill so the stopped state is what is measured.
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
echo 999999 > "$SUBHURD_BASE/demo/pids/splice"
out=$(bash "$ROOT/tools/subhurd-status" demo)
case "$out" in *state\ stopped*) echo "ok: status stopped";; *) echo "FAIL: status stopped: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/tools/subhurd-list")
case "$out" in *"demo"*stopped*) echo "ok: list stopped";; *) echo "FAIL: list stopped: $out"; FAILURES=$((FAILURES+1));; esac
# second stop is idempotent
expect_rc 0 "stop idempotent" bash "$ROOT/tools/subhurd-stop" demo
# eph refusal
mkdir -p "$SUBHURD_BASE/eph-x"
expect_rc 1 "stop refuses eph" bash "$ROOT/tools/subhurd-stop" eph-x
expect_rc 1 "start refuses eph" bash "$ROOT/tools/subhurd-start" eph-x

# --- config editing ----------------------------------------------------
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
bash "$ROOT/tools/subhurd-config" demo port=23910 >/dev/null
grep -q '^port 23910' "$SUBHURD_BASE/demo/config" && echo "ok: config port edit" || { echo "FAIL: config port"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/tools/subhurd-config" demo slot=9 >/dev/null
grep -q '^slot 9' "$SUBHURD_BASE/demo/config" && grep -q '^mux eth0m/9' "$SUBHURD_BASE/demo/config" \
  && [ -d "$SUBHURD_BASE/.slots/9" ] && [ ! -d "$SUBHURD_BASE/.slots/1" ] \
  && echo "ok: config slot move claims/releases" || { echo "FAIL: config slot move"; FAILURES=$((FAILURES+1)); }
expect_rc 2 "config bad slot 5" bash "$ROOT/tools/subhurd-config" demo slot=5
# Slot range tracks SUBHURD_MAXSLOTS (default 63): 64 refused by
# default, allowed when the pool is raised.
expect_rc 2 "config slot 64 refused at default pool" bash "$ROOT/tools/subhurd-config" demo slot=64
SUBHURD_MAXSLOTS=100 bash "$ROOT/tools/subhurd-config" demo slot=64 >/dev/null \
  && grep -q '^slot 64' "$SUBHURD_BASE/demo/config" \
  && echo "ok: config slot 64 allowed at raised pool" || { echo "FAIL: config raised-pool slot"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/tools/subhurd-config" demo slot=9 >/dev/null
# claim-slot ceiling: 246 refused (245 = gate MAX_SLOTS).
expect_rc 2 "claim-slot refuses MAXSLOTS 246" env SUBHURD_MAXSLOTS=246 bash "$ROOT/tools/subhurd-claim-slot"
# start on missing/incomplete records refuses before touching add.
expect_rc 1 "start missing NAME" bash "$ROOT/tools/subhurd-start" nosuch2
mkdir -p "$SUBHURD_BASE/incomplete1"
expect_rc 1 "start incomplete refuses" bash "$ROOT/tools/subhurd-start" incomplete1
expect_rc 2 "config unknown key" bash "$ROOT/tools/subhurd-config" demo bogus=1
bash "$ROOT/tools/subhurd-config" demo layer-timeout=30 >/dev/null
grep -q '^layer-timeout 30' "$SUBHURD_BASE/demo/config" && echo "ok: config layer-timeout edit (appends line)" || { echo "FAIL: config layer-timeout"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/tools/subhurd-config" demo layer-timeout=45 >/dev/null
grep -q '^layer-timeout 45' "$SUBHURD_BASE/demo/config" && echo "ok: config layer-timeout rewrite" || { echo "FAIL: config layer-timeout rewrite"; FAILURES=$((FAILURES+1)); }
expect_rc 2 "config bad layer-timeout" bash "$ROOT/tools/subhurd-config" demo layer-timeout=-1
# running config refused
echo $$ > "$SUBHURD_BASE/demo/pids/boot"
expect_rc 1 "config refuses running" bash "$ROOT/tools/subhurd-config" demo port=2211
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"

# --- snapshot: running refused, stopped ok, list -----------------------
echo $$ > "$SUBHURD_BASE/demo/pids/boot"
expect_rc 1 "snapshot refuses running" bash "$ROOT/tools/subhurd-snapshot" demo
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
bash "$ROOT/tools/subhurd-snapshot" demo baseline >/dev/null
[ -d "$SUBHURD_BASE/.snapshots/demo" ] || { echo "FAIL: snapshot dir"; FAILURES=$((FAILURES+1)); }
snap=$(ls "$SUBHURD_BASE/.snapshots/demo" | head -1)
grep -q '^source demo' "$SUBHURD_BASE/.snapshots/demo/$snap/meta" && echo "ok: snapshot meta" || { echo "FAIL: snapshot meta"; FAILURES=$((FAILURES+1)); }
grep -q demo-host "$SUBHURD_BASE/.snapshots/demo/$snap/upper/etc/hostname" && echo "ok: snapshot upper copied" || { echo "FAIL: snapshot copy"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/tools/subhurd-snapshot" --list demo | grep -q baseline && echo "ok: snapshot --list label" || { echo "FAIL: snapshot list"; FAILURES=$((FAILURES+1)); }

# --- clone from live-stopped and from snapshot -------------------------
bash "$ROOT/tools/subhurd-clone" demo fork1 >/dev/null
[ -f "$STORE/upper/fork1/etc/hostname" ] && ! [ -f "$STORE/upper/fork1/etc/subhurd-id" ] \
  && echo "ok: clone drops identity marker" || { echo "FAIL: clone marker"; FAILURES=$((FAILURES+1)); }
grep -q '^name fork1' "$SUBHURD_BASE/fork1/config" && echo "ok: clone config name" || { echo "FAIL: clone config"; FAILURES=$((FAILURES+1)); }
clone_slot=$(awk '/^slot /{print $2}' "$SUBHURD_BASE/fork1/config")
[ "$clone_slot" != 9 ] && echo "ok: clone gets own slot" || { echo "FAIL: clone slot shares"; FAILURES=$((FAILURES+1)); }
expect_rc 1 "clone refuses existing NEW" bash "$ROOT/tools/subhurd-clone" demo fork1
bash "$ROOT/tools/subhurd-clone" "demo:$snap" fork2 >/dev/null
[ -d "$STORE/upper/fork2" ] && echo "ok: clone from snapshot" || { echo "FAIL: clone snapshot"; FAILURES=$((FAILURES+1)); }
# Regression: find emits ./etc/...; dest paths must strip the ./ or
# the fork gains a bogus etc/etc/ tree and loses etc/hostname.
[ ! -d "$STORE/upper/fork2/etc/etc" ] && grep -q fork2 "$STORE/upper/fork2/etc/hostname" 2>/dev/null \
  || { grep -q demo "$STORE/upper/fork2/etc/hostname" 2>/dev/null && [ ! -d "$STORE/upper/fork2/etc/etc" ]; } \
  && echo "ok: clone has no nested etc/etc" || { echo "FAIL: clone nested etc/etc (./ prefix bug)"; FAILURES=$((FAILURES+1)); }
# Deep-tree regression: cp -a on pre-created dirs nested copies
# (var/log/log) and ballooned forks 50x; first-boot sessions wedged
# on the corrupted paths.  Directories must be mkdir-only here.
mkdir -p "$STORE/upper/demo/var/log/sub" "$STORE/upper/demo/etc/pam.d"
echo deeplog > "$STORE/upper/demo/var/log/sub/deep.log"
echo pamcfg > "$STORE/upper/demo/etc/pam.d/sshd"
bash "$ROOT/tools/subhurd-clone" demo forkdeep >/dev/null
if [ ! -d "$STORE/upper/forkdeep/var/log/log" ] && [ ! -d "$STORE/upper/forkdeep/etc/pam.d/pam.d" ] \
   && grep -q deeplog "$STORE/upper/forkdeep/var/log/sub/deep.log" \
   && grep -q pamcfg "$STORE/upper/forkdeep/etc/pam.d/sshd"; then
  echo "ok: clone deep tree copies without nesting"
else
  echo "FAIL: clone deep tree nesting (find shows:)"; find "$STORE/upper/forkdeep" 2>/dev/null | head -20
  FAILURES=$((FAILURES+1))
fi
expect_rc 1 "clone missing snapshot" bash "$ROOT/tools/subhurd-clone" "demo:nosuchstamp" fork3

# --- rename --------------------------------------------------------------
bash "$ROOT/tools/subhurd-rename" fork1 renamed1 >/dev/null
grep -q '^name renamed1' "$SUBHURD_BASE/renamed1/config" && [ -d "$STORE/upper/renamed1" ] \
  && echo "ok: rename moves dir+upper+config" || { echo "FAIL: rename"; FAILURES=$((FAILURES+1)); }
[ ! -e "$SUBHURD_BASE/fork1" ] && echo "ok: rename removes old" || { echo "FAIL: rename old remains"; FAILURES=$((FAILURES+1)); }
echo $$ > "$SUBHURD_BASE/renamed1/pids/boot"
expect_rc 1 "rename refuses running" bash "$ROOT/tools/subhurd-rename" renamed1 other
echo 999999 > "$SUBHURD_BASE/renamed1/pids/boot"

# --- gc --------------------------------------------------------------------
mkdir -p "$SUBHURD_BASE/eph-dead/pids" "$STORE/upper/eph-dead"
echo 999999 > "$SUBHURD_BASE/eph-dead/pids/boot"
mkdir -p "$STORE/upper/orphan1"
mkdir -p "$SUBHURD_BASE/.slots/42"
printf 'name eph-dead\nslot 40\nip 10.0.2.50\nmux eth0m/40\nport 2240\nmode ephemeral\ncreated 1\n' > "$SUBHURD_BASE/eph-dead/config"
out=$(bash "$ROOT/tools/subhurd-gc" --dry-run)
case "$out" in *eph-dead*) echo "ok: gc dry-run reports eph";; *) echo "FAIL: gc dry-run: $out"; FAILURES=$((FAILURES+1));; esac
[ -d "$SUBHURD_BASE/eph-dead" ] && echo "ok: gc dry-run keeps" || { echo "FAIL: gc dry-run deleted"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/tools/subhurd-gc" >/dev/null
[ ! -e "$SUBHURD_BASE/eph-dead" ] && [ ! -e "$STORE/upper/orphan1" ] && [ ! -d "$SUBHURD_BASE/.slots/42" ] \
  && echo "ok: gc removes eph/orphan-upper/slot" || { echo "FAIL: gc sweep"; FAILURES=$((FAILURES+1)); }
# persistent demo (dead boot, no stopped marker after config edits?) must survive gc
[ -d "$SUBHURD_BASE/demo" ] && echo "ok: gc keeps persistent" || { echo "FAIL: gc deleted persistent"; FAILURES=$((FAILURES+1)); }

# --- nesting full B addressing (source-level contract) ------------------
# Nested adds derive 10.0.(2+depth).(slot+10) on the parent mux
# while top-level stays 10.0.2.*; gateway derives from the /24 in
# subhurd-init (.x -> .2).  The parent mux + dual-interface pfinet
# live in the runsystem hook (eth0m bridged to /dev/eth0, second
# pfinet device /dev/eth0m/0); prep addresses vdev 0 only and
# verifies by reading back (never an eth0:0 alias on the live
# parent pfinet, which wedges).
grep -q 'FABRIC3=\$((2 + DEPTH))' "$ROOT/tools/subhurd-add" \
  && echo "ok: nested IP derives fabric from depth" || { echo "FAIL: nested fabric derivation missing"; FAILURES=$((FAILURES+1)); }
grep -q 'IP=10\.0\.\$FABRIC3\.\$((SLOT + 10))' "$ROOT/tools/subhurd-add" \
  && echo "ok: nested IP on parent fabric in add" || { echo "FAIL: nested IP derivation missing"; FAILURES=$((FAILURES+1)); }
grep -q 'IP is not on this child' "$ROOT/tools/subhurd-add" \
  && echo "ok: --ip validated against fabric" || { echo "FAIL: --ip fabric validation missing"; FAILURES=$((FAILURES+1)); }
# Top-level (depth 0) fabric is 10.0.2 via FABRIC3=2+0 above.
grep -q 'FABRIC3=\$((2 + DEPTH))' "$ROOT/tools/subhurd-add" \
  && grep -q 'IP=10\.0\.\$FABRIC3' "$ROOT/tools/subhurd-add" \
  && echo "ok: top-level IP derivation kept (depth 0 fabric)" || { echo "FAIL: top-level IP derivation missing"; FAILURES=$((FAILURES+1)); }
! grep -q 'ifconfig eth0:0' "$ROOT/tools/subhurd-add" "$ROOT/tools/subhurd-boot" \
  && echo "ok: no parent-pfinet aliasing (wedged parents observed)" || { echo "FAIL: parent aliasing reintroduced"; FAILURES=$((FAILURES+1)); }
grep -q 'default_gateway' "$ROOT/src/masks.c" \
  && echo "ok: gateway derived from /24 in init" || { echo "FAIL: gateway derivation missing"; FAILURES=$((FAILURES+1)); }
grep -q -- '--interface=/dev/eth0m/0' "$ROOT/lib/runsystem.sh" \
  && echo "ok: dual-interface pfinet in hook (depth-1 branch)" || { echo "FAIL: dual pfinet missing from hook"; FAILURES=$((FAILURES+1)); }
grep -q 'subhurd-parent-mux' "$ROOT/lib/runsystem.sh" "$ROOT/tools/subhurd-boot" \
  && echo "ok: parent-mux marker gates hook (depth-2 safe)" || { echo "FAIL: parent-mux marker missing"; FAILURES=$((FAILURES+1)); }
grep -q -- '--interface=eth0 && break' "$ROOT/lib/runsystem.sh" \
  && echo "ok: plain pfinet branch for non-parents" || { echo "FAIL: plain pfinet branch missing"; FAILURES=$((FAILURES+1)); }
# Hook settrans retry (depth-2 wedge fix): hook-time translator
# children died at boot under nested procs, leaving /dev/log on the
# parent's pflocal (child sshd reauth then never rendezvoused).
# Each active install is wrapped in a bounded sleep-retry; the
# marker in hooks.c must match the hook's first line so existing
# uppers get the new span spliced in.
grep -q 'for i in 1 2 3; do /usr/bin/settrans -a /dev/log /hurd/pflocal && break' "$ROOT/lib/runsystem.sh" \
  && echo "ok: pflocal hook retry" || { echo "FAIL: pflocal hook retry missing"; FAILURES=$((FAILURES+1)); }
[ "$(grep -c 'for i in 1 2 3; do /usr/bin/settrans -a /servers/socket/2 /hurd/pfinet' "$ROOT/lib/runsystem.sh")" -eq 2 ] \
  && echo "ok: pfinet hook retries both branches" || { echo "FAIL: pfinet hook retry missing"; FAILURES=$((FAILURES+1)); }
grep -q 'subhurd-init hook retry:' "$ROOT/src/hooks.c" "$ROOT/lib/runsystem.sh" \
  && echo "ok: hook retry marker synced" || { echo "FAIL: hook retry marker out of sync"; FAILURES=$((FAILURES+1)); }
grep -q 'eth-multiplexer --interface=/dev/eth0' "$ROOT/lib/runsystem.sh" \
  && echo "ok: parent mux in hook" || { echo "FAIL: parent mux missing from hook"; FAILURES=$((FAILURES+1)); }
grep -q 'dev/eth0m/\$SLOT' "$ROOT/tools/subhurd-boot" \
  && echo "ok: nested -f binds parent vdev" || { echo "FAIL: nested -f binding missing"; FAILURES=$((FAILURES+1)); }
# Depth-2 + top-level reachability: depth cap 4 (not stopped at 1),
# per-child relay splices chained through ancestors, uniform splice
# already-running fast path for nested records.
grep -q 'PDEPTH0 + 1.*-le 4' "$ROOT/tools/subhurd-add" \
  && echo "ok: depth cap 4 in add" || { echo "FAIL: depth cap missing"; FAILURES=$((FAILURES+1)); }
# Mux-host marker at every non-local depth (depth<=1 gate stranded
# depth-2 hosts without /dev/eth0m for depth-3 prep): boot must
# gate on LOCAL only, never on a depth bound.
grep -q 'if \[ -z "$LOCAL" \]; then' "$ROOT/tools/subhurd-boot" \
  && echo "ok: mux marker for every non-local boot" || { echo "FAIL: mux marker depth gate regressed"; FAILURES=$((FAILURES+1)); }
! grep -q '_boot_depth" -le 1' "$ROOT/tools/subhurd-boot" \
  && echo "ok: no depth bound on mux marker" || { echo "FAIL: depth bound on mux marker"; FAILURES=$((FAILURES+1)); }
# Ancestor fabric-key append is bounded: hop cap + per-probe
# timeouts, so a wedged ancestor mount cannot hang the add.
grep -q '_hops.*-lt 8' "$ROOT/tools/subhurd-add" \
  && echo "ok: ancestor walk hop-capped" || { echo "FAIL: ancestor walk unbounded"; FAILURES=$((FAILURES+1)); }
grep -q 'timeout 5 stat "$MNT_ROOT/\$_anc/etc/hostname"' "$ROOT/tools/subhurd-add" \
  && echo "ok: ancestor probes time-bounded" || { echo "FAIL: ancestor probes unbounded"; FAILURES=$((FAILURES+1)); }
# Store/mnt whiteouts seeded at every depth (launcher has no
# --depth switch any more; confinement kept for nested children).
! grep -q 'depth_arg\|--depth=' "$ROOT/src/subhurd-overlay-mount.c" "$ROOT/tools/subhurd-boot" \
  && echo "ok: no depth-based mask skip" || { echo "FAIL: depth mask skip reintroduced"; FAILURES=$((FAILURES+1)); }
# Stale-upper heal in the seeder (raw stat + unlink-recreate).
grep -q 'io_stat (f, &st)' "$ROOT/src/subhurd-overlay-mount.c" \
  && echo "ok: whiteout heal stat present" || { echo "FAIL: whiteout heal missing"; FAILURES=$((FAILURES+1)); }
# eth0m strip for non-hosts in init (both mask paths).
[ "$(grep -c 'strip_eth0m_record ()' "$ROOT/src/masks.c")" -eq 2 ] \
  && echo "ok: eth0m strip on both mask paths" || { echo "FAIL: eth0m strip paths"; FAILURES=$((FAILURES+1)); }
grep -q 'RPORT=\$((3200 + SLOT))' "$ROOT/tools/subhurd-add" \
  && echo "ok: per-child relay port in add" || { echo "FAIL: relay port missing"; FAILURES=$((FAILURES+1)); }
grep -q 'RELAY_OK' "$ROOT/tools/subhurd-add" \
  && echo "ok: relay install+verify in add" || { echo "FAIL: relay install missing"; FAILURES=$((FAILURES+1)); }
grep -q 'tcpsplice -l 0\.0\.0\.0:\$PORT' "$ROOT/tools/subhurd-add" \
  && echo "ok: nested top-level splice present" || { echo "FAIL: nested splice missing"; FAILURES=$((FAILURES+1)); }
grep -q '3200 + SLOT' "$ROOT/tools/subhurd-teardown" \
  && echo "ok: relay reap by argv in teardown" || { echo "FAIL: relay reap missing"; FAILURES=$((FAILURES+1)); }
# Splice-loss race (rapid slot reuse): tcpsplice retries its bind,
# teardown waits for reaped splices to die, claim-slot does not
# reclaim from a live-splice owner.
grep -q 'usleep (250000)' "$ROOT/src/tcpsplice.c" \
  && echo "ok: tcpsplice bind retry" || { echo "FAIL: tcpsplice bind retry missing"; FAILURES=$((FAILURES+1)); }
grep -q 'SO_REUSEADDR' "$ROOT/src/tcpsplice.c" \
  && echo "ok: tcpsplice SO_REUSEADDR" || { echo "FAIL: SO_REUSEADDR missing"; FAILURES=$((FAILURES+1)); }
grep -q '_any' "$ROOT/tools/subhurd-teardown" \
  && echo "ok: teardown waits for splice reap" || { echo "FAIL: teardown splice wait missing"; FAILURES=$((FAILURES+1)); }
# Teardown latency (live-measured 2026-12-12): one grep scan, parallel
# TERM under one shared grace, bounded goaway.  The old serial shape
# (per-pidfile 10s grace x3 + sleep 2/1 + 30s goaway + up to 14 shell-
# loop /proc scans) stacked to ~32-37s on wedged processes; these pins
# keep the fast shape from regressing to it.
grep -q 'scan_procs ()' "$ROOT/tools/subhurd-teardown" \
  && grep -q "grep -a '' /proc" "$ROOT/tools/subhurd-teardown" \
  && echo "ok: teardown single grep scan" || { echo "FAIL: teardown scan_procs missing"; FAILURES=$((FAILURES+1)); }
grep -q 'TERM_GRACE_STEPS=10' "$ROOT/tools/subhurd-teardown" \
  && echo "ok: teardown shared TERM grace" || { echo "FAIL: teardown shared grace missing"; FAILURES=$((FAILURES+1)); }
grep -q 'GOAWAY_TIMEOUT=10' "$ROOT/tools/subhurd-teardown" \
  && echo "ok: teardown bounded goaway" || { echo "FAIL: teardown goaway bound missing"; FAILURES=$((FAILURES+1)); }
# Boot argv reap (--file-root=$MOUNT is boot's first argv token) and
# nonzero exit when the mount survives both goaways (add/stop/gate
# must learn a live mount instead of deleting under it).
grep -q 'boot_targets' "$ROOT/tools/subhurd-teardown" \
  && grep -q -- '--file-root=$_mount' "$ROOT/tools/subhurd-teardown" \
  && echo "ok: teardown boot argv reap" || { echo "FAIL: teardown boot argv missing"; FAILURES=$((FAILURES+1)); }
grep -q 'subhurd_pid_num' "$ROOT/lib/subhurd-lib.sh" \
  && grep -q 'subhurd_pid_live' "$ROOT/tools/subhurd-stop" \
  && echo "ok: shared pid validation in lib/stop" || { echo "FAIL: shared pid validation missing"; FAILURES=$((FAILURES+1)); }
# Optional hkproc inspection: init records proc flavour every boot
# (both mask paths), top gates only the relay path on it (ns stays
# flavour-blind), SUBHURD_NO_NS_SOCK suppresses the boot socket.
grep -q 'record_proc_flavour ()' "$ROOT/src/masks.c" \
  && [ "$(grep -c 'record_proc_flavour ();' "$ROOT/src/masks.c")" -ge 2 ] \
  && echo "ok: init records proc flavour on both mask paths" || { echo "FAIL: flavour record missing"; FAILURES=$((FAILURES+1)); }
grep -q 'FLAVOUR.*hkproc.*have_top_ps' "$ROOT/tools/subhurd-top" \
  && grep -q 'SUBHURD_INSPECTION' "$ROOT/tools/subhurd-top" \
  && grep -q 'FLAVOUR" = hkproc.*GVIA=top' "$ROOT/tools/subhurd-top" \
  && grep -q 'FLAVOUR_MARKER' "$ROOT/src/masks.c" \
  && grep -q 'subhurd_proc_flavour' "$ROOT/tools/subhurd-top" \
  && grep -q 'subhurd_proc_flavour' "$ROOT/tools/subhurd-add" \
  && grep -q 'timeout 3 head -n 1' "$ROOT/lib/subhurd-lib.sh" \
  && grep -q 'O_NONBLOCK' "$ROOT/src/masks.c" \
  && grep -q 'PROC_FLAVOUR_PROBE_MAX' "$ROOT/src/masks.c" \
  && echo "ok: top gates relay on proc flavour" || { echo "FAIL: top flavour gate missing"; FAILURES=$((FAILURES+1)); }
grep -q 'SUBHURD_NO_NS_SOCK' "$ROOT/tools/subhurd-boot" \
  && echo "ok: boot honours NO_NS_SOCK" || { echo "FAIL: NO_NS_SOCK knob missing"; FAILURES=$((FAILURES+1)); }
grep -q 'pids/splice' "$ROOT/tools/subhurd-claim-slot" \
  && echo "ok: claim-slot splice guard" || { echo "FAIL: claim-slot splice guard missing"; FAILURES=$((FAILURES+1)); }
grep -q 'subhurd_banner_ok 127\.0\.0\.1' "$ROOT/tools/subhurd-status" \
  && grep -q 'subhurd_banner_ok ()' "$ROOT/lib/subhurd-lib.sh" \
  && echo "ok: status probes splice port (shared banner helper)" || { echo "FAIL: status splice probe missing"; FAILURES=$((FAILURES+1)); }
# First-boot readiness: add must wait for a real SSH banner, not a
# bare connect (a connect succeeds against the splice long before
# the child's sshd listens, so add returned "ready" and the first
# login timed out during banner exchange).
[ "$(grep -c 'read -r -t 2 line' "$ROOT/tools/subhurd-add")" -ge 2 ] \
  && echo "ok: add polls for banner, not bare connect" || { echo "FAIL: add banner poll missing"; FAILURES=$((FAILURES+1)); }
grep -q -- '--lowerdir=' "$ROOT/tools/subhurd-boot" \
  && echo "ok: boot passes --lowerdir" || { echo "FAIL: boot lowerdir missing"; FAILURES=$((FAILURES+1)); }
grep -q 'span_start' "$ROOT/src/hooks.c" \
  && echo "ok: hook span replacement in init" || { echo "FAIL: hook span replacement missing"; FAILURES=$((FAILURES+1)); }

# --- nesting lifecycle guards (behavioral, temp BASE) -------------------
# A recorded parent with children: del/rename refuse outright;
# stop refuses while a child is live; config refuses slot/ip edits
# on the nested child.  Fixture: demo (top) <- nestedkid (depth 1).
mkdir -p "$SUBHURD_BASE/nestedkid/pids" "$STORE/upper/nestedkid"
printf 'name nestedkid\nslot 11\nip 10.0.3.21\nmux parent-eth0m/11\nport 2211\nmode persistent\ncreated 1\nparent demo\ndepth 1\ngateway 10.0.3.2\n' \
  > "$SUBHURD_BASE/nestedkid/config"
echo 999999 > "$SUBHURD_BASE/nestedkid/pids/boot"
expect_rc 1 "del refuses parent" bash "$ROOT/tools/subhurd-del" demo
expect_rc 1 "rename refuses parent" bash "$ROOT/tools/subhurd-rename" demo renamed0
# stop refuses only while the child is live
echo $$ > "$SUBHURD_BASE/nestedkid/pids/boot"
expect_rc 1 "stop refuses parent of live child" bash "$ROOT/tools/subhurd-stop" demo
echo 999999 > "$SUBHURD_BASE/nestedkid/pids/boot"
bash "$ROOT/tools/subhurd-stop" demo >/dev/null \
  && echo "ok: stop allows parent of dead child" || { echo "FAIL: stop dead-child parent"; FAILURES=$((FAILURES+1)); }
# config: slot/ip refused on the nested child; port allowed
expect_rc 1 "config refuses nested slot" bash "$ROOT/tools/subhurd-config" nestedkid slot=12
expect_rc 1 "config refuses nested ip" bash "$ROOT/tools/subhurd-config" nestedkid ip=10.0.3.22
bash "$ROOT/tools/subhurd-config" nestedkid port=2212 >/dev/null \
  && grep -q '^port 2212' "$SUBHURD_BASE/nestedkid/config" \
  && echo "ok: config allows nested port edit" || { echo "FAIL: nested port edit"; FAILURES=$((FAILURES+1)); }
# status/list show the parent relationship
out=$(bash "$ROOT/tools/subhurd-status" nestedkid)
case "$out" in *"parent demo depth 1"*) echo "ok: status shows parent/depth";; *) echo "FAIL: status parent: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/tools/subhurd-list")
case "$out" in *PARENT*nestedkid*demo*) echo "ok: list shows parent column";; *) echo "FAIL: list parent: $out"; FAILURES=$((FAILURES+1));; esac

# --- depth-2 fixture: grandkid (depth 2) under nestedkid ---------------
mkdir -p "$SUBHURD_BASE/grandkid/pids" "$STORE/upper/grandkid"
printf 'name grandkid\nslot 12\nip 10.0.4.22\nmux parent-eth0m/12\nport 2212\nmode persistent\ncreated 1\nparent nestedkid\ndepth 2\ngateway 10.0.4.2\n' \
  > "$SUBHURD_BASE/grandkid/config"
echo 999999 > "$SUBHURD_BASE/grandkid/pids/boot"
expect_rc 1 "del refuses depth-1 parent of depth-2" bash "$ROOT/tools/subhurd-del" nestedkid
expect_rc 1 "rename refuses depth-1 parent" bash "$ROOT/tools/subhurd-rename" nestedkid renamedk
echo $$ > "$SUBHURD_BASE/grandkid/pids/boot"
expect_rc 1 "stop refuses depth-1 parent of live grandchild" bash "$ROOT/tools/subhurd-stop" nestedkid
out=$(bash "$ROOT/tools/subhurd-status" grandkid)
case "$out" in *"parent nestedkid depth 2"*) echo "ok: status shows depth-2 parent";; *) echo "FAIL: status depth2: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/tools/subhurd-list")
case "$out" in *grandkid*nestedkid*) echo "ok: list shows depth-2 parent";; *) echo "FAIL: list depth2: $out"; FAILURES=$((FAILURES+1));; esac

# --- depth cap + eph-parent ban (behavioral, temp BASE) -------------------
# Depth 3 parent -> depth 4 child is ALLOWED (cap 4); a depth-4
# parent -> depth 5 child is refused.  Fixtures only need config
# files: the cap and eph checks run before any boot/ssh.
mkdir -p "$SUBHURD_BASE/deep3" "$SUBHURD_BASE/deep4"
printf 'name deep3\nslot 13\nip 10.0.5.23\nport 2213\nmode persistent\ncreated 1\nparent grandkid\ndepth 3\ngateway 10.0.5.2\n' \
  > "$SUBHURD_BASE/deep3/config"
printf 'name deep4\nslot 14\nip 10.0.6.24\nport 2214\nmode persistent\ncreated 1\nparent deep3\ndepth 4\ngateway 10.0.6.2\n' \
  > "$SUBHURD_BASE/deep4/config"
# depth 5 under depth-4 parent: refused by the cap (before boot).
expect_rc 1 "add refuses depth 5" bash "$ROOT/tools/subhurd-add" toodeep --parent deep4
# eph parent: refused before config/boot checks.
mkdir -p "$SUBHURD_BASE/eph-par"
printf 'name eph-par\nslot 15\nip 10.0.2.25\nport 2215\nmode ephemeral\ncreated 1\n' \
  > "$SUBHURD_BASE/eph-par/config"
out=$(bash "$ROOT/tools/subhurd-add" ephkid --parent eph-par 2>&1); rc=$?
if [ $rc -eq 1 ] && case "$out" in *persistent*) true;; *) false;; esac; then
  echo "ok: add refuses eph parent"
else
  echo "FAIL: add eph parent (rc=$rc): $out"; FAILURES=$((FAILURES+1))
fi
# depth 3 under depth-2 parent passes the cap (fails later, at boot
# prep, on a host fixture with no parent ssh -- any failure past the
# cap check proves the cap let it through; assert it is NOT the cap
# message).
out=$(bash "$ROOT/tools/subhurd-add" deepkid --parent grandkid 2>&1); rc=$?
case "$out" in
  *"exceeds the supported nesting depth"*) echo "FAIL: depth-3 child wrongly cap-refused: $out"; FAILURES=$((FAILURES+1)) ;;
  *) echo "ok: depth-3 child passes cap (fails later on fixture: rc=$rc)" ;;
esac

# --- restart guard with NO pidfiles (regression) --------------------------
# An existing record whose pidfiles were never written (aborted
# create, manual cleanup) must not abort add under set -e:
# $(cat missing) exits 1 and, as an assignment, kills the script
# silently with rc 0.  Fixture: top-level record (parent top, so
# the restart path needs no parent ssh), config exists, pids/
# empty, slot already claimed.  Add must proceed past the guard:
# teardown (stub) runs, slot reclaimed, boot launched (pids/boot
# written).  With the bug it exits 0 before any of that.
mkdir -p "$SUBHURD_BASE/nopids/pids" "$STORE/upper/nopids" "$SUBHURD_BASE/.slots/16"
printf 'name nopids\nslot 16\nip 10.0.2.26\nmux eth0m/16\nport 2216\nmode persistent\ncreated 1\nparent top\ndepth 0\n' \
  > "$SUBHURD_BASE/nopids/config"
: > "$SUBHURD_TEARDOWN_LOG"
# Bound the run: past the guard, add launches boot and polls for
# an sshd banner that will never come on this host fixture.
# SUBHURD_SSH_TIMEOUT=1 keeps the poll to one iteration; the
# outer timeout is the belt.  The assertions below (teardown
# stub invoked, pids/boot written) are what distinguish fixed
# from broken -- with the bug, neither happens and rc is 0.
out=$(SUBHURD_SSH_TIMEOUT=1 timeout 30 bash "$ROOT/tools/subhurd-add" nopids 2>&1); rc=$?
if [ -f "$SUBHURD_BASE/nopids/pids/boot" ] \
   && grep -q -- "nopids --keep-upper" "$SUBHURD_TEARDOWN_LOG"; then
  echo "ok: add proceeds past guard with no pidfiles (teardown+boot)"
else
  echo "FAIL: add with no pidfiles aborted at guard (rc=$rc): $out"; FAILURES=$((FAILURES+1))
fi

# --- gc residue retry (behavioral) -----------------------------------------
# An orphan upper whose proc-like dir cannot be unlinked on the
# first rm (simulated by a stub rm that fails once) must be
# goaway-retried by remove_tree's second pass.  The stub rm fails
# the first -rf of the orphan path only; the retry rm (no -rf
# difference visible) succeeds because the stub counts calls.
mkdir -p "$STORE/upper/resid1/proc"
echo x > "$STORE/upper/resid1/proc/f"
mkdir -p "$T/rmstub"
cat > "$T/rmstub/rm" <<'STUB'
#!/bin/sh
# Fail the first rm -rf of any path containing resid1; count in a file.
case "$*" in *resid1*)
  n=$(cat "$T_RM_COUNT" 2>/dev/null || echo 0)
  n=$((n + 1)); echo "$n" > "$T_RM_COUNT"
  [ "$n" -le 1 ] && exit 1
  ;;
esac
exec /bin/rm "$@"
STUB
chmod +x "$T/rmstub/rm"
export T_RM_COUNT="$T/rm.count"; rm -f "$T_RM_COUNT"
PATH="$T/rmstub:$PATH" bash "$ROOT/tools/subhurd-gc" >/dev/null 2>&1
[ ! -e "$STORE/upper/resid1" ] \
  && echo "ok: gc retries residue removal" || { echo "FAIL: gc residue retry"; FAILURES=$((FAILURES+1)); }
[ "$(cat "$T_RM_COUNT" 2>/dev/null)" -ge 2 ] \
  && echo "ok: gc second rm attempted" || { echo "FAIL: gc second rm (count=$(cat "$T_RM_COUNT" 2>/dev/null))"; FAILURES=$((FAILURES+1)); }
# Whitespace-named dir in the residue sweep: the find/read walk
# must survive a space (print0 discipline, as in diff/export).
mkdir -p "$STORE/upper/resid2/has space"
echo x > "$STORE/upper/resid2/has space/f"
rm -f "$T_RM_COUNT"
sed -i 's/resid1/resid2/' "$T/rmstub/rm"
PATH="$T/rmstub:$PATH" bash "$ROOT/tools/subhurd-gc" >/dev/null 2>&1
[ ! -e "$STORE/upper/resid2" ] \
  && echo "ok: gc sweep survives whitespace names" || { echo "FAIL: gc whitespace sweep"; FAILURES=$((FAILURES+1)); }

# --- logs/console ------------------------------------------------------------
mkdir -p "$T/mnt/demo/var/log"
printf 'boot line\n' > "$SUBHURD_BASE/demo/console.log"
printf 'hook line\n' > "$T/mnt/demo/var/log/nullhook.log"
out=$(bash "$ROOT/tools/subhurd-logs" demo)
case "$out" in *"boot line"*hook\ line*) echo "ok: logs collects console+hook";; *) echo "FAIL: logs: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/tools/subhurd-logs" demo --child-only)
case "$out" in *"hook line"*boot\ line*) echo "FAIL: logs child-only leaked top";; *hook\ line*) echo "ok: logs --child-only";; *) echo "FAIL: logs child-only: $out"; FAILURES=$((FAILURES+1));; esac
# Overlay diagnostics: launcher writes $BASE/<name>/overlay.log
# (read-only mount reasons); logs must surface it top-side.
printf 'overlay diag line\n' > "$SUBHURD_BASE/demo/overlay.log"
out=$(bash "$ROOT/tools/subhurd-logs" demo)
case "$out" in *"overlay diag line"*) echo "ok: logs collects overlay.log";; *) echo "FAIL: logs overlay: $out"; FAILURES=$((FAILURES+1));; esac
# Read-only-mount boot retry: subhurd-boot goaways a translator
# whose overlay.log holds the read-only reason and remounts once,
# so a self-test that fails transiently under load heals without
# an operator re-add; the retry is bounded to one attempt.
grep -q 'retrying once after read-only mount' "$ROOT/tools/subhurd-boot" \
  && grep -q 'timeout 10 settrans -g' "$ROOT/tools/subhurd-boot" \
  && echo "ok: boot retries read-only mount once" || { echo "FAIL: boot read-only retry missing"; FAILURES=$((FAILURES+1)); }
out=$(bash "$ROOT/tools/subhurd-logs" demo --child-only)
case "$out" in *"overlay diag line"*) echo "FAIL: logs child-only leaked overlay";; *) echo "ok: logs --child-only excludes overlay";; *) echo "FAIL: logs child-only overlay: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/tools/subhurd-console" demo --no-follow -n 5)
case "$out" in *"boot line"*) echo "ok: console attaches log";; *) echo "FAIL: console: $out"; FAILURES=$((FAILURES+1));; esac
expect_rc 1 "console missing subhurd" bash "$ROOT/tools/subhurd-console" nosuch

# --- diff/export/apply -----------------------------------------------------
# Fixture: demo's upper carries a file, a same-layer marker pair
# (victim hidden beside .wh.victim), an opaque dir, and a deep path.
# showtrans/settrans are Hurd tools absent on the host: stub them so
# the whiteout record is a plain file named in a sidecar.  The stub
# showtrans prints the chrdev record exactly when the sidecar says
# the node is a whiteout; the stub settrans creates the sidecar.
mkdir -p "$T/stubbin"
# The stub sidecar is keyed by the FULL upper-relative path
# (<uppername>/<rel>), so showtrans on demo's etc/gonefile and
# settrans on fork1's etc/gonefile are independent records.
cat > "$T/stubbin/showtrans" <<'EOS'
#!/bin/sh
rel=${1#"$SUBHURD_UPPER_STORE"/upper/}
if [ -f "$SUBHURD_STUB_WH/$rel" ]; then
  printf '/hurd/chrdev\0%s\0%s' 0 0
else
  exit 1
fi
EOS
cat > "$T/stubbin/settrans" <<'EOS'
#!/bin/sh
# settrans -c NODE /hurd/chrdev 0 0  -> plant the whiteout sidecar.
shift
node=$1
rel=${node#"$SUBHURD_UPPER_STORE"/upper/}
mkdir -p "$(dirname "$SUBHURD_STUB_WH/$rel")"
: > "$SUBHURD_STUB_WH/$rel"
EOS
chmod +x "$T/stubbin/showtrans" "$T/stubbin/settrans"
export SUBHURD_STUB_WH=$T/wh
mkdir -p "$SUBHURD_STUB_WH"
mkdir -p "$STORE/upper/demo/var/log" "$STORE/upper/demo/opaquedir" "$STORE/upper/demo/etc"
echo deep-data > "$STORE/upper/demo/var/log/deep.log"
echo secret > "$STORE/upper/demo/etc/victim"
echo hidden-sibling > "$STORE/upper/demo/etc/.wh.victim"
echo inner > "$STORE/upper/demo/opaquedir/inner"
: > "$STORE/upper/demo/opaquedir/.wh..wh..opq"
ln -s /etc/hostname "$STORE/upper/demo/etc/linkname"
# A real whiteout node (deleted path), via the stub sidecar.
echo gone > "$STORE/upper/demo/etc/gonefile"
mkdir -p "$SUBHURD_STUB_WH/demo/etc"; : > "$SUBHURD_STUB_WH/demo/etc/gonefile"

export PATH="$T/stubbin:$PATH"
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
EXP=$T/demo-export.tar
if bash "$ROOT/tools/subhurd-export" demo "$EXP" >/dev/null 2>&1; then
  echo "ok: export succeeds"
else
  echo "FAIL: export rc"; FAILURES=$((FAILURES+1))
fi
if tar -tf "$EXP" >/dev/null 2>&1; then
  echo "ok: export is a readable tar"
  tar -tf "$EXP" | grep -q 'etc/victim' && echo "FAIL: same-layer victim exported (must be hidden)" && FAILURES=$((FAILURES+1)) || echo "ok: same-layer victim hidden in export"
  tar -tf "$EXP" | grep -q 'etc/gonefile' && echo "FAIL: whiteout path archived" && FAILURES=$((FAILURES+1)) || echo "ok: whiteout path not archived"
  tar -xOf "$EXP" ./.deleted 2>/dev/null | grep -qx 'etc/victim' && echo "ok: victim listed in .deleted" || { echo "FAIL: victim not in .deleted"; FAILURES=$((FAILURES+1)); }
  tar -xOf "$EXP" ./.deleted 2>/dev/null | grep -qx 'etc/gonefile' && echo "ok: whiteout listed in .deleted" || { echo "FAIL: gonefile not in .deleted"; FAILURES=$((FAILURES+1)); }
  tar -xOf "$EXP" ./.deleted 2>/dev/null | grep -qx 'opaquedir/' && echo "ok: opaque dir listed" || { echo "FAIL: opaque not listed"; FAILURES=$((FAILURES+1)); }
  tar -tf "$EXP" | grep -q 'var/log/deep.log' && echo "ok: deep file exported" || { echo "FAIL: deep file missing"; FAILURES=$((FAILURES+1)); }
else
  echo "FAIL: export tar unreadable"; FAILURES=$((FAILURES+1))
fi

# Apply to a fresh stopped target (fork2, cloned from the snapshot
# earlier: its upper is replaced entry-wise by the replay).
bash "$ROOT/tools/subhurd-apply" fork2 "$EXP" >/dev/null 2>&1; rc=$?
if [ $rc -eq 0 ]; then echo "ok: apply succeeds"; else echo "FAIL: apply rc=$rc"; FAILURES=$((FAILURES+1)); fi
grep -q deep-data "$STORE/upper/fork2/var/log/deep.log" 2>/dev/null && echo "ok: applied deep file" || { echo "FAIL: applied deep file missing"; FAILURES=$((FAILURES+1)); }
[ -f "$STORE/upper/fork2/opaquedir/.wh..wh..opq" ] && echo "ok: opaque marker seeded" || { echo "FAIL: opaque marker missing"; FAILURES=$((FAILURES+1)); }
# The stub sidecar is keyed <uppername>/<rel>: fork2's victim and
# gonefile whiteouts must exist as records, never as copied files.
[ -f "$SUBHURD_STUB_WH/fork2/etc/victim" ] && echo "ok: victim whiteout seeded" || { echo "FAIL: victim whiteout not seeded"; FAILURES=$((FAILURES+1)); }
[ -f "$SUBHURD_STUB_WH/fork2/etc/gonefile" ] && echo "ok: whiteout seeded (settrans stub)" || { echo "FAIL: whiteout not seeded"; FAILURES=$((FAILURES+1)); }
[ -L "$STORE/upper/fork2/etc/linkname" ] && echo "ok: symlink replayed" || { echo "FAIL: symlink not replayed"; FAILURES=$((FAILURES+1)); }

# diff tree apply (DIR form, no tar).
bash "$ROOT/tools/subhurd-diff" demo "$T/difftree" >/dev/null 2>&1
if [ -f "$T/difftree/.deleted" ] && grep -qx 'etc/victim' "$T/difftree/.deleted"; then
  echo "ok: diff lists same-layer victim"
else
  echo "FAIL: diff .deleted victim"; FAILURES=$((FAILURES+1))
fi
bash "$ROOT/tools/subhurd-apply" fork2 "$T/difftree" >/dev/null 2>&1; rc=$?
if [ $rc -eq 0 ] && grep -q deep-data "$STORE/upper/fork2/var/log/deep.log" 2>/dev/null; then
  echo "ok: apply from diff tree"
else
  echo "FAIL: apply from diff tree rc=$rc"; FAILURES=$((FAILURES+1))
fi

# Running target refused.
mkdir -p "$SUBHURD_BASE/fork2/pids"
echo $$ > "$SUBHURD_BASE/fork2/pids/boot"
expect_rc 1 "apply refuses running" bash "$ROOT/tools/subhurd-apply" fork2 "$EXP"
echo 999999 > "$SUBHURD_BASE/fork2/pids/boot"

# Crafted archives refused before writing: absolute path, .. path,
# and a .wh.* file member.
mkdir -p "$T/evil" && echo pwned > "$T/evil/payload"
( cd "$T/evil" && tar -cf "$T/evil.tar" payload )
python3 - "$T/evil.tar" <<'PYEOF'
import sys, tarfile
path = sys.argv[1]
# Append an absolute-path member.
import io
data = b"pwned\n"
info = tarfile.TarInfo("/etc/pwned")
info.size = len(data)
with tarfile.open(path, "a") as tf:
    tf.addfile(info, io.BytesIO(data))
# Append a .. member.
info = tarfile.TarInfo("../escape")
info.size = len(data)
with tarfile.open(path, "a") as tf:
    tf.addfile(info, io.BytesIO(data))
# Append a .wh.* file member.
info = tarfile.TarInfo("etc/.wh.evil")
info.size = len(data)
with tarfile.open(path, "a") as tf:
    tf.addfile(info, io.BytesIO(data))
PYEOF
expect_rc 1 "apply refuses crafted tar" bash "$ROOT/tools/subhurd-apply" fork2 "$T/evil.tar"
[ ! -e "$STORE/upper/fork2/etc/pwned" ] && [ ! -e "$T/escape" ] \
  && echo "ok: crafted tar wrote nothing" || { echo "FAIL: crafted tar escaped"; FAILURES=$((FAILURES+1)); }
# Bad .deleted line refused.
mkdir -p "$T/baddeleted" && printf '../escape\n' > "$T/baddeleted/.deleted"
expect_rc 1 "apply refuses bad .deleted" bash "$ROOT/tools/subhurd-apply" fork2 "$T/baddeleted"

# --- parent-local (Option B) ----------------------------------------------
# Marker defaulting + private registry + descendant list + top
# refusal.  Fixture: parent `par` (slot 8, top record) with marker
# file (SUBHURD_ID_FILE) naming it.  Inside-mode add must create
# the record under $BASE/local/par/<name> with local=1, private
# fabric IP (10.0.(16+8).x), parent-of-record, and claim its slot
# in the PRIVATE registry -- never the top one.  Boot/prep cannot
# run on the host (no Hurd/ifconfig vdev), so adds are bounded:
# record + slot assertions distinguish landed-vs-refused; the
# banner poll fail (SSH_TIMEOUT=1) after boot launch is expected
# fixture noise, exactly like the nopids case above.
mkdir -p "$SUBHURD_BASE/par/pids" "$SUBHURD_BASE/local" "$T/idfile.d"
printf 'name par\nslot 8\nip 10.0.2.18\nmux eth0m/8\nport 2208\nmode persistent\ncreated 1\nparent top\ndepth 0\n' \
  > "$SUBHURD_BASE/par/config"
mkdir -p "$SUBHURD_BASE/.slots/8"
printf 'par\n' > "$T/idfile.d/subhurd-id"
# Mismatch: explicit --parent disagreeing with the marker refused.
out=$(SUBHURD_ID_FILE=$T/idfile.d/subhurd-id bash "$ROOT/tools/subhurd-add" whatever --parent other 2>&1); rc=$?
case "$out" in
  *"disagrees with this subhurd"*) echo "ok: inside-parent --parent mismatch refused";;
  *) echo "FAIL: mismatch not refused rc=$rc: $out"; FAILURES=$((FAILURES+1));;
esac
# Defaulting: omitted --parent inside creates a local record.
out=$(SUBHURD_ID_FILE=$T/idfile.d/subhurd-id SUBHURD_SSH_TIMEOUT=1 timeout 30 bash "$ROOT/tools/subhurd-add" lk1 2>&1); rc=$?
LCFG=$SUBHURD_BASE/local/par/lk1/config
if [ -f "$LCFG" ] \
   && grep -qx 'local 1' "$LCFG" \
   && grep -qx 'parent par' "$LCFG" \
   && grep -q '^ip 10\.0\.24\.' "$LCFG" \
   && [ -d "$SUBHURD_BASE/local/par/.slots/$(awk '/^slot /{print $2}' "$LCFG")" ] \
   && [ ! -e "$SUBHURD_BASE/lk1" ]; then
  echo "ok: inside-parent add creates local record (private fabric, private slot)"
else
  echo "FAIL: local add record wrong (rc=$rc): $out"; cat "$LCFG" 2>/dev/null; ls "$SUBHURD_BASE/local/par/" 2>/dev/null; FAILURES=$((FAILURES+1))
fi
# Explicit matching --parent inside also works (restart path:
# record exists, boot dead on host -> teardown stub + relaunch).
out=$(SUBHURD_ID_FILE=$T/idfile.d/subhurd-id SUBHURD_SSH_TIMEOUT=1 timeout 30 bash "$ROOT/tools/subhurd-add" lk1 --parent par 2>&1); rc=$?
case "$out" in
  *"disagrees"*) echo "FAIL: matching --parent refused: $out"; FAILURES=$((FAILURES+1));;
  *) echo "ok: explicit matching --parent accepted inside";;
esac
# Fabric key bootstrap: a full-B nested add with no parent.key
# generates it (and authorizes the pub half) instead of dying at
# the readability check.  HOME points at a temp dir so the
# append lands in $T/home/.ssh, never the real one.  The add
# itself then fails later (no parent mux on the host) -- the
# key assertions are what matter: generated private+pub at
# 0600/0644-ish, pub authorized, message printed.
_never=$(SUBHURD_PARENT_KEY=$T/base/parent.key HOME=$T/home true 2>/dev/null; echo ok)
rm -f "$SUBHURD_BASE/parent.key" "$SUBHURD_BASE/parent.key.pub"
rm -rf "$T/home"; mkdir -p "$T/home"
out=$(HOME=$T/home timeout 30 bash "$ROOT/tools/subhurd-add" nestboot --parent par 2>&1); rc=$?
if [ -s "$SUBHURD_BASE/parent.key" ] && [ -s "$SUBHURD_BASE/parent.key.pub" ] \
   && [ "$(stat -c %a "$SUBHURD_BASE/parent.key")" = 600 ] \
   && grep -Fq "$(cat "$SUBHURD_BASE/parent.key.pub")" "$T/home/.ssh/authorized_keys" 2>/dev/null \
   && case "$out" in *"generated parent fabric key"*) true;; *) false;; esac; then
  echo "ok: nested add bootstraps parent fabric key"
else
  echo "FAIL: fabric key bootstrap (rc=$rc): $out"; ls -la "$SUBHURD_BASE"/parent.key* "$T/home/.ssh/" 2>&1; FAILURES=$((FAILURES+1))
fi
# Partial pair: private half present, .pub missing (crashed
# earlier bootstrap / hand-copied key).  Must regenerate as a
# pair, not strand: new key material differs, pub authorized.
cp "$SUBHURD_BASE/parent.key" "$T/partial.key"
rm -f "$SUBHURD_BASE/parent.key.pub"
out=$(HOME=$T/home timeout 30 bash "$ROOT/tools/subhurd-add" nestboot2 --parent par 2>&1); rc=$?
if [ -s "$SUBHURD_BASE/parent.key.pub" ] \
   && ! cmp -s "$T/partial.key" "$SUBHURD_BASE/parent.key" \
   && [ "$(stat -c %a "$SUBHURD_BASE/parent.key")" = 600 ] \
   && grep -Fq "$(cat "$SUBHURD_BASE/parent.key.pub")" "$T/home/.ssh/authorized_keys" 2>/dev/null; then
  echo "ok: partial fabric pair regenerated"
else
  echo "FAIL: partial-pair regeneration (rc=$rc): $out"; ls -la "$SUBHURD_BASE"/parent.key* 2>&1; FAILURES=$((FAILURES+1))
fi
# List inside: descendants only (lk1 shown; unrelated top rows and
# par itself hidden).
out=$(SUBHURD_ID_FILE=$T/idfile.d/subhurd-id bash "$ROOT/tools/subhurd-list" 2>&1)
case "$out" in
  *lk1*) echo "ok: inside list shows private child";;
  *) echo "FAIL: inside list missing lk1: $out"; FAILURES=$((FAILURES+1));;
esac
case "$out" in
  *demo*) echo "FAIL: inside list leaked unrelated record"; FAILURES=$((FAILURES+1));;
  *) echo "ok: inside list hides unrelated records";;
esac
# List at top: local record hidden, owner note printed.
out=$(bash "$ROOT/tools/subhurd-list" 2>&1)
case "$out" in
  *lk1*) echo "FAIL: top list leaked local record"; FAILURES=$((FAILURES+1));;
  *"parent-local"*) echo "ok: top list hides local record with owner note";;
  *) echo "FAIL: top list missing owner note: $out"; FAILURES=$((FAILURES+1));;
esac
# Top-level refused lifecycle on a local record (forged top copy
# of lk1 under $BASE, as a merged-view copy-up could produce):
# del/stop/start refuse with manage-inside; status reports stale
# with the pointer (read-only census).
mkdir -p "$SUBHURD_BASE/lk1/pids"
cp "$LCFG" "$SUBHURD_BASE/lk1/config"
expect_rc 1 "top del refuses local" bash "$ROOT/tools/subhurd-del" lk1
expect_rc 1 "top stop refuses local" bash "$ROOT/tools/subhurd-stop" lk1
expect_rc 1 "top start refuses local" bash "$ROOT/tools/subhurd-start" lk1
out=$(bash "$ROOT/tools/subhurd-status" lk1 2>&1); rc=$?
case "$out" in
  *"parent-local"*manage\ inside*) echo "ok: top status reports local pointer";;
  *) echo "FAIL: top status local rc=$rc: $out"; FAILURES=$((FAILURES+1));;
esac
# Deferred data tools refuse local records (top copy above is the
# target here; inside, the same refusal fires on the local DIR).
expect_rc 1 "snapshot refuses local" bash "$ROOT/tools/subhurd-snapshot" lk1
expect_rc 1 "config refuses local" bash "$ROOT/tools/subhurd-config" lk1 quota=100
expect_rc 1 "rename refuses local" bash "$ROOT/tools/subhurd-rename" lk1 lk1x
expect_rc 1 "export refuses local" bash "$ROOT/tools/subhurd-export" lk1 "$T/lk1.tar"
expect_rc 1 "diff refuses local" bash "$ROOT/tools/subhurd-diff" lk1
expect_rc 1 "apply refuses local" bash "$ROOT/tools/subhurd-apply" lk1 "$T/lk1.tar"
expect_rc 1 "clone refuses local source" bash "$ROOT/tools/subhurd-clone" lk1 lk1c
# gc inside a parent refuses (merged top sweeps would be wrong-registry).
expect_rc 1 "gc refuses inside parent" env SUBHURD_ID_FILE=$T/idfile.d/subhurd-id bash "$ROOT/tools/subhurd-gc"
LSLOT=$(awk '/^slot /{print $2}' "$LCFG" 2>/dev/null)
# Inside del removes the local record + private slot + private
# upper (regression: REG_BASE was dirname-twice = top $BASE, so
# the private upper/slot leaked and a re-add reused the stale
# upper with the old slot's interfaces/IP).
out=$(SUBHURD_ID_FILE=$T/idfile.d/subhurd-id bash "$ROOT/tools/subhurd-del" lk1 2>&1); rc=$?
if [ $rc -eq 0 ] && [ ! -e "$SUBHURD_BASE/local/par/lk1" ] \
   && [ ! -e "$SUBHURD_BASE/local/par/upper-store/upper/lk1" ] \
   && [ ! -d "$SUBHURD_BASE/local/par/.slots/$LSLOT" ]; then
  echo "ok: inside del removes local record, upper and slot"
else
  echo "FAIL: inside del rc=$rc: $out"; FAILURES=$((FAILURES+1))
fi
rm -rf "$SUBHURD_BASE/lk1"

if [ $FAILURES -ne 0 ]; then
  echo "FAIL ($FAILURES failures)"
  exit 1
fi
echo "PASS (shell lifecycle/data tools)"
