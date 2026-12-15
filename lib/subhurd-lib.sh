# subhurd-lib.sh: shared helpers for the subhurd management tools.
#
# Sourced (never executed) by every tools/subhurd-* script.  Deployed
# to $BASE/bin/subhurd-lib.sh alongside the tools; each tool sources
# it from its own directory so loose-tree runs (tests/test-shell.sh
# TEMP BASE, or a checkout root) and installed runs ($BASE/bin) both
# find the sibling copy:
#
#   . "$(dirname "$0")/subhurd-lib.sh"   # bash tools
#   . "$(dirname "$0")/subhurd-lib.sh"   # sh tools (POSIX subset only)
#
# Keep this file POSIX-sh clean (subhurd-boot and subhurd-net-setup
# are #!/bin/sh): no bashisms.  Tools may still override BASE/STORE
# after sourcing; the defaults here mirror the historical per-tool
# assignments exactly.
#
# Parent-local (Option B) private children: a subhurd created from
# inside its parent registers ONLY under that parent's private
# registry -- $BASE/local/<parent>/ as its BASE (records, .slots),
# with its own upper-store and mnt roots under the same private
# root.  The helpers below are the single place that knows that
# layout, the /etc/subhurd-id marker contract, and the
# private-fabric subnet derivation, so add/del/stop/start/status/
# list/top cannot drift on any of them.

# Storage roots (env-overridable, as before).
SUBHURD_BASE=${SUBHURD_BASE:-/var/lib/subhurds}
SUBHURD_UPPER_STORE=${SUBHURD_UPPER_STORE:-$SUBHURD_BASE/upper-store}
SUBHURD_OVERLAY_MNT=${SUBHURD_OVERLAY_MNT:-$SUBHURD_BASE/mnt}
BASE=$SUBHURD_BASE
STORE=$SUBHURD_UPPER_STORE
MNT_ROOT=$SUBHURD_OVERLAY_MNT

# subhurd_valid_name NAME: 0 iff NAME is a safe single path component
# under $BASE/$STORE.  This rule is security-relevant (NAME becomes
# rm -rf / record paths in several tools), which is why it lives in
# exactly one place.  Rejects empty, slash, dot-dot, chars outside
# [a-z0-9_-], and leading/trailing dash.
subhurd_valid_name () {
  case "$1" in
    ''|*/*|*..*|*[!a-z0-9_-]*|-*|*-) return 1 ;;
    *) return 0 ;;
  esac
}

# subhurd_cfg DIR KEY: print KEY's value from DIR/config ("key value"
# lines), empty when absent/unreadable.  Callers that need to tell
# absent from empty test -n on the result, as before.
subhurd_cfg () {
  awk -v k="$2" '$1 == k {print $2; exit}' "$1/config" 2>/dev/null
}

# subhurd_banner_ok HOST PORT: 0 iff HOST:PORT answers an SSH
# banner within the bound (bare connect is not enough: a
# half-started sshd binds then dies per-session).  Uses bash
# /dev/tcp, so callers must be #!/bin/bash (status/top are).
# 3s outer / 2s read, status's long-standing probe shape.
subhurd_banner_ok () {
  timeout 3 bash -c "exec 3<>/dev/tcp/$1/$2; IFS= read -r -t 2 line <&3; case \$line in SSH-*) exit 0;; *) exit 1;; esac" 2>/dev/null
}

# subhurd_pid_live PIDFILE: 0 iff the pidfile names a live pid
# (>1 and kill -0 succeeds).  Garbage/empty/0 pidfiles read dead,
# matching subhurd-status/subhurd-gc's guarded checks.
subhurd_pid_live () {
  [ -f "$1" ] || return 1
  _sl_p=$(cat "$1" 2>/dev/null)
  case "$_sl_p" in ''|*[!0-9]*) return 1 ;; esac
  [ "$_sl_p" -gt 1 ] 2>/dev/null && kill -0 "$_sl_p" 2>/dev/null
}

# subhurd_pid_num PIDFILE: print the validated pid (>1) or nothing.
# Same validation as subhurd_pid_live (garbage/empty/0/missing print
# nothing); tools that need the number itself (teardown targets,
# status display) share the one rule instead of re-validating.
subhurd_pid_num () {
  [ -f "$1" ] || return 0
  _sn_p=$(cat "$1" 2>/dev/null)
  case "$_sn_p" in ''|*[!0-9]*) return 0 ;; esac
  [ "$_sn_p" -gt 1 ] 2>/dev/null && echo "$_sn_p"
}

# --- Parent-local (Option B) helpers ---------------------------------
# Private-fabric third octet base: full-B depth fabrics occupy
# 10.0.(2+depth) = 3..6 at cap 4 (add).  A parent's private subnet
# is 10.0.(16 + parent_slot)/24: parent slots are top-level-unique,
# so private subnets never collide with each other, with depth
# fabrics, or with a different parent's private children.  One
# constant, one derivation -- every tool must agree.
SUBHURD_LOCAL_FABRIC_BASE=16

# subhurd_marker_first_line PATH: print PATH's first line (without
# trailing newline), bounded by timeout 3.  Every marker read in
# the tools goes through this one place: markers live inside a
# subhurd's overlay upper, and an unbounded read of a wedged
# overlay would hang the caller (top at startup, add in its
# ready path, anything resolving a parent) with nothing to time
# it out.  Empty on missing/unreadable/timed-out.  timeout(1)
# exists on every target (the tools already depend on it).
subhurd_marker_first_line () {
  timeout 3 head -n 1 "$1" 2>/dev/null || true
}

# subhurd_proc_flavour MNTDIR NAME: print NAME's recorded proc
# flavour (hkproc/stock/unknown) from MNTDIR/NAME/etc/subhurd-proc,
# the marker subhurd-init rewrites every boot from a file-probe
# of /hurd/proc.  Anything else (missing marker, garbage, timeout)
# is unknown -- the safe latch: consumer gates (top's relay path)
# then skip the risky path while flavour-blind paths still run.
# MNTDIR is the registry mount root the caller resolved (top's
# default $MNT_ROOT, or a parent's private registry inside it).
subhurd_proc_flavour () {
  _spf=$(subhurd_marker_first_line "$1/$2/etc/subhurd-proc" | tr -d ' \t\r')
  case "$_spf" in hkproc|stock|unknown) echo "$_spf" ;; *) echo unknown ;; esac
  unset _spf
}

# subhurd_marker_parent: print the enclosing subhurd's name from
# the /etc/subhurd-id marker (written by subhurd-init on first
# boot; content is the subhurd's own name, newline-terminated),
# empty when absent (top level) or malformed.  The marker SELECTS
# the parent for defaulting; it never authorizes anything --
# depth cap, eph ban and slot claims still run against the
# recorded config.  SUBHURD_ID_FILE overrides the path (host
# tests cannot write /etc).
subhurd_marker_parent () {
  _smf=${SUBHURD_ID_FILE:-/etc/subhurd-id}
  [ -f "$_smf" ] || return 0
  _smv=$(subhurd_marker_first_line "$_smf" | tr -d ' \t\r\n')
  subhurd_valid_name "$_smv" 2>/dev/null && [ -n "$_smv" ] && echo "$_smv"
  unset _smf _smv
}

# subhurd_local_root PARENT: print PARENT's private registry root
# ($BASE/local/<parent>).  $BASE here is the CALLER's base (top
# level when asking about a top child's private children via this
# helper from tools that resolved the parent record; inside the
# parent it is the parent's own $BASE view, and the private root
# is the same path -- writes copy up into the parent's upper,
# which is exactly the confinement Option B wants).  Validates
# PARENT because it becomes rm -rf path components downstream.
subhurd_local_root () {
  subhurd_valid_name "$1" || return 1
  echo "$BASE/local/$1"
}

# subhurd_find_local NAME: if NAME is a private (local=1) record
# under the marker parent's private registry, print its DIR.
# Empty otherwise.  Used by del/status/stop to resolve a bare
# NAME inside-first: inside the parent, the local registry is
# authoritative for that name (a top-level record of the same
# name, visible merged, is a different subhurd).
subhurd_find_local () {
  _sf_marker=$(subhurd_marker_parent)
  [ -n "$_sf_marker" ] || return 0
  _sf_dir=$BASE/local/$_sf_marker/$1
  if [ -f "$_sf_dir/config" ] \
     && [ "$(awk '/^local /{print $2}' "$_sf_dir/config" 2>/dev/null)" = 1 ]; then
    echo "$_sf_dir"
  fi
  unset _sf_marker _sf_dir
}

# subhurd_is_local DIR: 0 iff DIR/config records `local 1`.
subhurd_is_local () {
  [ "$(awk '/^local /{print $2}' "$1/config" 2>/dev/null)" = 1 ]
}

# subhurd_refuse_local TOOL DIR: if DIR is a parent-local record,
# print the refusal (deferred data tools: snapshot/clone/rename/
# config/export/diff/apply operate on top-registry paths and
# would mislead or corrupt if run against a private record) and
# return 1.  Callers: `[ -z "$DIR" ] || subhurd_refuse_local ... || exit 1`
# shape kept explicit at each call site for readability.
subhurd_refuse_local () {
  if subhurd_is_local "$2"; then
    echo "$1: $2 is parent-local (recorded under its parent's local registry); data tools do not support local records yet" >&2
    return 1
  fi
  return 0
}
