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
cp "$ROOT/subhurd-claim-slot" "$SUBHURD_BASE/bin/subhurd-claim-slot"
chmod +x "$SUBHURD_BASE/bin/subhurd-claim-slot"
chmod +x "$SUBHURD_BASE/bin/subhurd-teardown"
cp "$ROOT/subhurd-teardown" "$SUBHURD_BASE/bin/subhurd-teardown.real" 2>/dev/null || true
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
         subhurd-net-setup subhurd-teardown subhurd-stop subhurd-start \
         subhurd-restart subhurd-status subhurd-logs subhurd-console \
         subhurd-snapshot subhurd-clone subhurd-rename subhurd-config subhurd-gc; do
  bash "$ROOT/$s" --help >/dev/null 2>&1
  rc=$?
  if [ $rc -eq 0 ]; then echo "ok: $s --help"; else echo "FAIL: $s --help rc=$rc"; FAILURES=$((FAILURES + 1)); fi
done

# --- name validation -------------------------------------------------
mksub demo 1 10.0.2.11 23901 demo-host
expect_rc 2 "status bad NAME traversal" bash "$ROOT/subhurd-status" '../etc'
expect_rc 2 "stop bad NAME" bash "$ROOT/subhurd-stop" 'a/b'
expect_rc 1 "status missing NAME" bash "$ROOT/subhurd-status" nosuch
expect_rc 1 "rename missing OLD" bash "$ROOT/subhurd-rename" nosuch x
expect_rc 2 "clone bad NEWNAME" bash "$ROOT/subhurd-clone" demo 'Bad Name'

# --- status/list state derivation ------------------------------------
out=$(bash "$ROOT/subhurd-status" demo)
case "$out" in *state\ degraded*) echo "ok: status live boot + no sshd = degraded";; *) echo "FAIL: status degraded: $out"; FAILURES=$((FAILURES+1));; esac
bash "$ROOT/subhurd-status" demo >/dev/null 2>&1; rc=$?
[ $rc -ne 0 ] && echo "ok: status degraded exits nonzero" || { echo "FAIL: status degraded rc=0"; FAILURES=$((FAILURES+1)); }

echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
out=$(bash "$ROOT/subhurd-status" demo)
case "$out" in *state\ stale*) echo "ok: dead boot = stale";; *) echo "FAIL: stale: $out"; FAILURES=$((FAILURES+1));; esac

# splice-alone must not read running in list
echo $$ > "$SUBHURD_BASE/demo/pids/splice"
out=$(bash "$ROOT/subhurd-list")
case "$out" in *"demo"*stale*) echo "ok: list splice-alone = stale";; *) echo "FAIL: list splice-alone: $out"; FAILURES=$((FAILURES+1));; esac

# --- stop writes marker; start clears it (stubbed add) ---------------
echo $$ > "$SUBHURD_BASE/demo/pids/boot"
bash "$ROOT/subhurd-stop" demo >/dev/null
[ -f "$SUBHURD_BASE/demo/stopped" ] && echo "ok: stop writes marker" || { echo "FAIL: stop marker"; FAILURES=$((FAILURES+1)); }
grep -q -- "--keep-upper" "$SUBHURD_TEARDOWN_LOG" && echo "ok: stop passes --keep-upper" || { echo "FAIL: stop keep-upper"; FAILURES=$((FAILURES+1)); }
# The stub teardown does not kill the pid (real teardown does);
# simulate the kill so the stopped state is what is measured.
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
echo 999999 > "$SUBHURD_BASE/demo/pids/splice"
out=$(bash "$ROOT/subhurd-status" demo)
case "$out" in *state\ stopped*) echo "ok: status stopped";; *) echo "FAIL: status stopped: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/subhurd-list")
case "$out" in *"demo"*stopped*) echo "ok: list stopped";; *) echo "FAIL: list stopped: $out"; FAILURES=$((FAILURES+1));; esac
# second stop is idempotent
expect_rc 0 "stop idempotent" bash "$ROOT/subhurd-stop" demo
# eph refusal
mkdir -p "$SUBHURD_BASE/eph-x"
expect_rc 1 "stop refuses eph" bash "$ROOT/subhurd-stop" eph-x
expect_rc 1 "start refuses eph" bash "$ROOT/subhurd-start" eph-x

# --- config editing ----------------------------------------------------
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
bash "$ROOT/subhurd-config" demo port=23910 >/dev/null
grep -q '^port 23910' "$SUBHURD_BASE/demo/config" && echo "ok: config port edit" || { echo "FAIL: config port"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/subhurd-config" demo slot=9 >/dev/null
grep -q '^slot 9' "$SUBHURD_BASE/demo/config" && grep -q '^mux eth0m/9' "$SUBHURD_BASE/demo/config" \
  && [ -d "$SUBHURD_BASE/.slots/9" ] && [ ! -d "$SUBHURD_BASE/.slots/1" ] \
  && echo "ok: config slot move claims/releases" || { echo "FAIL: config slot move"; FAILURES=$((FAILURES+1)); }
expect_rc 2 "config bad slot 5" bash "$ROOT/subhurd-config" demo slot=5
expect_rc 2 "config unknown key" bash "$ROOT/subhurd-config" demo bogus=1
# running config refused
echo $$ > "$SUBHURD_BASE/demo/pids/boot"
expect_rc 1 "config refuses running" bash "$ROOT/subhurd-config" demo port=2211
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"

# --- snapshot: running refused, stopped ok, list -----------------------
echo $$ > "$SUBHURD_BASE/demo/pids/boot"
expect_rc 1 "snapshot refuses running" bash "$ROOT/subhurd-snapshot" demo
echo 999999 > "$SUBHURD_BASE/demo/pids/boot"
bash "$ROOT/subhurd-snapshot" demo baseline >/dev/null
[ -d "$SUBHURD_BASE/.snapshots/demo" ] || { echo "FAIL: snapshot dir"; FAILURES=$((FAILURES+1)); }
snap=$(ls "$SUBHURD_BASE/.snapshots/demo" | head -1)
grep -q '^source demo' "$SUBHURD_BASE/.snapshots/demo/$snap/meta" && echo "ok: snapshot meta" || { echo "FAIL: snapshot meta"; FAILURES=$((FAILURES+1)); }
grep -q demo-host "$SUBHURD_BASE/.snapshots/demo/$snap/upper/etc/hostname" && echo "ok: snapshot upper copied" || { echo "FAIL: snapshot copy"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/subhurd-snapshot" --list demo | grep -q baseline && echo "ok: snapshot --list label" || { echo "FAIL: snapshot list"; FAILURES=$((FAILURES+1)); }

# --- clone from live-stopped and from snapshot -------------------------
bash "$ROOT/subhurd-clone" demo fork1 >/dev/null
[ -f "$STORE/upper/fork1/etc/hostname" ] && ! [ -f "$STORE/upper/fork1/etc/subhurd-id" ] \
  && echo "ok: clone drops identity marker" || { echo "FAIL: clone marker"; FAILURES=$((FAILURES+1)); }
grep -q '^name fork1' "$SUBHURD_BASE/fork1/config" && echo "ok: clone config name" || { echo "FAIL: clone config"; FAILURES=$((FAILURES+1)); }
clone_slot=$(awk '/^slot /{print $2}' "$SUBHURD_BASE/fork1/config")
[ "$clone_slot" != 9 ] && echo "ok: clone gets own slot" || { echo "FAIL: clone slot shares"; FAILURES=$((FAILURES+1)); }
expect_rc 1 "clone refuses existing NEW" bash "$ROOT/subhurd-clone" demo fork1
bash "$ROOT/subhurd-clone" "demo:$snap" fork2 >/dev/null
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
bash "$ROOT/subhurd-clone" demo forkdeep >/dev/null
if [ ! -d "$STORE/upper/forkdeep/var/log/log" ] && [ ! -d "$STORE/upper/forkdeep/etc/pam.d/pam.d" ] \
   && grep -q deeplog "$STORE/upper/forkdeep/var/log/sub/deep.log" \
   && grep -q pamcfg "$STORE/upper/forkdeep/etc/pam.d/sshd"; then
  echo "ok: clone deep tree copies without nesting"
else
  echo "FAIL: clone deep tree nesting (find shows:)"; find "$STORE/upper/forkdeep" 2>/dev/null | head -20
  FAILURES=$((FAILURES+1))
fi
expect_rc 1 "clone missing snapshot" bash "$ROOT/subhurd-clone" "demo:nosuchstamp" fork3

# --- rename --------------------------------------------------------------
bash "$ROOT/subhurd-rename" fork1 renamed1 >/dev/null
grep -q '^name renamed1' "$SUBHURD_BASE/renamed1/config" && [ -d "$STORE/upper/renamed1" ] \
  && echo "ok: rename moves dir+upper+config" || { echo "FAIL: rename"; FAILURES=$((FAILURES+1)); }
[ ! -e "$SUBHURD_BASE/fork1" ] && echo "ok: rename removes old" || { echo "FAIL: rename old remains"; FAILURES=$((FAILURES+1)); }
echo $$ > "$SUBHURD_BASE/renamed1/pids/boot"
expect_rc 1 "rename refuses running" bash "$ROOT/subhurd-rename" renamed1 other
echo 999999 > "$SUBHURD_BASE/renamed1/pids/boot"

# --- gc --------------------------------------------------------------------
mkdir -p "$SUBHURD_BASE/eph-dead/pids" "$STORE/upper/eph-dead"
echo 999999 > "$SUBHURD_BASE/eph-dead/pids/boot"
mkdir -p "$STORE/upper/orphan1"
mkdir -p "$SUBHURD_BASE/.slots/42"
printf 'name eph-dead\nslot 40\nip 10.0.2.50\nmux eth0m/40\nport 2240\nmode ephemeral\ncreated 1\n' > "$SUBHURD_BASE/eph-dead/config"
out=$(bash "$ROOT/subhurd-gc" --dry-run)
case "$out" in *eph-dead*) echo "ok: gc dry-run reports eph";; *) echo "FAIL: gc dry-run: $out"; FAILURES=$((FAILURES+1));; esac
[ -d "$SUBHURD_BASE/eph-dead" ] && echo "ok: gc dry-run keeps" || { echo "FAIL: gc dry-run deleted"; FAILURES=$((FAILURES+1)); }
bash "$ROOT/subhurd-gc" >/dev/null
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
grep -q 'FABRIC3=\$((2 + DEPTH))' "$ROOT/subhurd-add" \
  && echo "ok: nested IP derives fabric from depth" || { echo "FAIL: nested fabric derivation missing"; FAILURES=$((FAILURES+1)); }
grep -q 'IP=10\.0\.\$FABRIC3\.\$((SLOT + 10))' "$ROOT/subhurd-add" \
  && echo "ok: nested IP on parent fabric in add" || { echo "FAIL: nested IP derivation missing"; FAILURES=$((FAILURES+1)); }
grep -q 'IP is not on this child' "$ROOT/subhurd-add" \
  && echo "ok: --ip validated against fabric" || { echo "FAIL: --ip fabric validation missing"; FAILURES=$((FAILURES+1)); }
# Top-level (depth 0) fabric is 10.0.2 via FABRIC3=2+0 above.
grep -q 'FABRIC3=\$((2 + DEPTH))' "$ROOT/subhurd-add" \
  && grep -q 'IP=10\.0\.\$FABRIC3' "$ROOT/subhurd-add" \
  && echo "ok: top-level IP derivation kept (depth 0 fabric)" || { echo "FAIL: top-level IP derivation missing"; FAILURES=$((FAILURES+1)); }
! grep -q 'ifconfig eth0:0' "$ROOT/subhurd-add" "$ROOT/subhurd-boot" \
  && echo "ok: no parent-pfinet aliasing (wedged parents observed)" || { echo "FAIL: parent aliasing reintroduced"; FAILURES=$((FAILURES+1)); }
grep -q 'default_gateway' "$ROOT/subhurd-init.c" \
  && echo "ok: gateway derived from /24 in init" || { echo "FAIL: gateway derivation missing"; FAILURES=$((FAILURES+1)); }
grep -q -- '--interface=/dev/eth0m/0' "$ROOT/hooks/runsystem.sh" \
  && echo "ok: dual-interface pfinet in hook" || { echo "FAIL: dual pfinet missing from hook"; FAILURES=$((FAILURES+1)); }
grep -q 'eth-multiplexer --interface=/dev/eth0' "$ROOT/hooks/runsystem.sh" \
  && echo "ok: parent mux in hook" || { echo "FAIL: parent mux missing from hook"; FAILURES=$((FAILURES+1)); }
grep -q 'dev/eth0m/\$SLOT' "$ROOT/subhurd-boot" \
  && echo "ok: nested -f binds parent vdev" || { echo "FAIL: nested -f binding missing"; FAILURES=$((FAILURES+1)); }
# Depth-2 + top-level reachability: depth cap 3 (not stopped at 1),
# per-child relay splices chained through ancestors, uniform splice
# already-running fast path for nested records.
grep -q 'PDEPTH0 + 1.*-le 3' "$ROOT/subhurd-add" \
  && echo "ok: depth cap 3 in add" || { echo "FAIL: depth cap missing"; FAILURES=$((FAILURES+1)); }
grep -q 'RPORT=\$((3200 + SLOT))' "$ROOT/subhurd-add" \
  && echo "ok: per-child relay port in add" || { echo "FAIL: relay port missing"; FAILURES=$((FAILURES+1)); }
grep -q 'RELAY_OK' "$ROOT/subhurd-add" \
  && echo "ok: relay install+verify in add" || { echo "FAIL: relay install missing"; FAILURES=$((FAILURES+1)); }
grep -q 'tcpsplice -l 0\.0\.0\.0:\$PORT' "$ROOT/subhurd-add" \
  && echo "ok: nested top-level splice present" || { echo "FAIL: nested splice missing"; FAILURES=$((FAILURES+1)); }
grep -q '3200 + SLOT' "$ROOT/subhurd-teardown" \
  && echo "ok: relay reap by argv in teardown" || { echo "FAIL: relay reap missing"; FAILURES=$((FAILURES+1)); }
# Splice-loss race (rapid slot reuse): tcpsplice retries its bind,
# teardown waits for reaped splices to die, claim-slot does not
# reclaim from a live-splice owner.
grep -q 'usleep (250000)' "$ROOT/tcpsplice.c" \
  && echo "ok: tcpsplice bind retry" || { echo "FAIL: tcpsplice bind retry missing"; FAILURES=$((FAILURES+1)); }
grep -q 'SO_REUSEADDR' "$ROOT/tcpsplice.c" \
  && echo "ok: tcpsplice SO_REUSEADDR" || { echo "FAIL: SO_REUSEADDR missing"; FAILURES=$((FAILURES+1)); }
grep -q '_any' "$ROOT/subhurd-teardown" \
  && echo "ok: teardown waits for splice reap" || { echo "FAIL: teardown splice wait missing"; FAILURES=$((FAILURES+1)); }
grep -q 'pids/splice' "$ROOT/subhurd-claim-slot" \
  && echo "ok: claim-slot splice guard" || { echo "FAIL: claim-slot splice guard missing"; FAILURES=$((FAILURES+1)); }
grep -q '/dev/tcp/127\.0\.0\.1/\$PORT' "$ROOT/subhurd-status" \
  && echo "ok: status probes splice port" || { echo "FAIL: status splice probe missing"; FAILURES=$((FAILURES+1)); }
# First-boot readiness: add must wait for a real SSH banner, not a
# bare connect (a connect succeeds against the splice long before
# the child's sshd listens, so add returned "ready" and the first
# login timed out during banner exchange).
[ "$(grep -c 'read -r -t 2 line' "$ROOT/subhurd-add")" -ge 2 ] \
  && echo "ok: add polls for banner, not bare connect" || { echo "FAIL: add banner poll missing"; FAILURES=$((FAILURES+1)); }
grep -q -- '--lowerdir=' "$ROOT/subhurd-boot" \
  && echo "ok: boot passes --lowerdir" || { echo "FAIL: boot lowerdir missing"; FAILURES=$((FAILURES+1)); }
grep -q 'span_start' "$ROOT/subhurd-init.c" \
  && echo "ok: hook span replacement in init" || { echo "FAIL: hook span replacement missing"; FAILURES=$((FAILURES+1)); }

# --- nesting lifecycle guards (behavioral, temp BASE) -------------------
# A recorded parent with children: del/rename refuse outright;
# stop refuses while a child is live; config refuses slot/ip edits
# on the nested child.  Fixture: demo (top) <- nestedkid (depth 1).
mkdir -p "$SUBHURD_BASE/nestedkid/pids" "$STORE/upper/nestedkid"
printf 'name nestedkid\nslot 11\nip 10.0.3.21\nmux parent-eth0m/11\nport 2211\nmode persistent\ncreated 1\nparent demo\ndepth 1\ngateway 10.0.3.2\n' \
  > "$SUBHURD_BASE/nestedkid/config"
echo 999999 > "$SUBHURD_BASE/nestedkid/pids/boot"
expect_rc 1 "del refuses parent" bash "$ROOT/subhurd-del" demo
expect_rc 1 "rename refuses parent" bash "$ROOT/subhurd-rename" demo renamed0
# stop refuses only while the child is live
echo $$ > "$SUBHURD_BASE/nestedkid/pids/boot"
expect_rc 1 "stop refuses parent of live child" bash "$ROOT/subhurd-stop" demo
echo 999999 > "$SUBHURD_BASE/nestedkid/pids/boot"
bash "$ROOT/subhurd-stop" demo >/dev/null \
  && echo "ok: stop allows parent of dead child" || { echo "FAIL: stop dead-child parent"; FAILURES=$((FAILURES+1)); }
# config: slot/ip refused on the nested child; port allowed
expect_rc 1 "config refuses nested slot" bash "$ROOT/subhurd-config" nestedkid slot=12
expect_rc 1 "config refuses nested ip" bash "$ROOT/subhurd-config" nestedkid ip=10.0.3.22
bash "$ROOT/subhurd-config" nestedkid port=2212 >/dev/null \
  && grep -q '^port 2212' "$SUBHURD_BASE/nestedkid/config" \
  && echo "ok: config allows nested port edit" || { echo "FAIL: nested port edit"; FAILURES=$((FAILURES+1)); }
# status/list show the parent relationship
out=$(bash "$ROOT/subhurd-status" nestedkid)
case "$out" in *"parent demo depth 1"*) echo "ok: status shows parent/depth";; *) echo "FAIL: status parent: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/subhurd-list")
case "$out" in *PARENT*nestedkid*demo*) echo "ok: list shows parent column";; *) echo "FAIL: list parent: $out"; FAILURES=$((FAILURES+1));; esac

# --- depth-2 fixture: grandkid (depth 2) under nestedkid ---------------
mkdir -p "$SUBHURD_BASE/grandkid/pids" "$STORE/upper/grandkid"
printf 'name grandkid\nslot 12\nip 10.0.4.22\nmux parent-eth0m/12\nport 2212\nmode persistent\ncreated 1\nparent nestedkid\ndepth 2\ngateway 10.0.4.2\n' \
  > "$SUBHURD_BASE/grandkid/config"
echo 999999 > "$SUBHURD_BASE/grandkid/pids/boot"
expect_rc 1 "del refuses depth-1 parent of depth-2" bash "$ROOT/subhurd-del" nestedkid
expect_rc 1 "rename refuses depth-1 parent" bash "$ROOT/subhurd-rename" nestedkid renamedk
echo $$ > "$SUBHURD_BASE/grandkid/pids/boot"
expect_rc 1 "stop refuses depth-1 parent of live grandchild" bash "$ROOT/subhurd-stop" nestedkid
out=$(bash "$ROOT/subhurd-status" grandkid)
case "$out" in *"parent nestedkid depth 2"*) echo "ok: status shows depth-2 parent";; *) echo "FAIL: status depth2: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/subhurd-list")
case "$out" in *grandkid*nestedkid*) echo "ok: list shows depth-2 parent";; *) echo "FAIL: list depth2: $out"; FAILURES=$((FAILURES+1));; esac

# --- logs/console ------------------------------------------------------------
mkdir -p "$T/mnt/demo/var/log"
printf 'boot line\n' > "$SUBHURD_BASE/demo/console.log"
printf 'hook line\n' > "$T/mnt/demo/var/log/nullhook.log"
out=$(bash "$ROOT/subhurd-logs" demo)
case "$out" in *"boot line"*hook\ line*) echo "ok: logs collects console+hook";; *) echo "FAIL: logs: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/subhurd-logs" demo --child-only)
case "$out" in *"hook line"*boot\ line*) echo "FAIL: logs child-only leaked top";; *hook\ line*) echo "ok: logs --child-only";; *) echo "FAIL: logs child-only: $out"; FAILURES=$((FAILURES+1));; esac
out=$(bash "$ROOT/subhurd-console" demo --no-follow -n 5)
case "$out" in *"boot line"*) echo "ok: console attaches log";; *) echo "FAIL: console: $out"; FAILURES=$((FAILURES+1));; esac
expect_rc 1 "console missing subhurd" bash "$ROOT/subhurd-console" nosuch

if [ $FAILURES -ne 0 ]; then
  echo "FAIL ($FAILURES failures)"
  exit 1
fi
echo "PASS (shell lifecycle/data tools)"
