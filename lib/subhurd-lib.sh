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

# subhurd_pid_live PIDFILE: 0 iff the pidfile names a live pid
# (>1 and kill -0 succeeds).  Garbage/empty/0 pidfiles read dead,
# matching subhurd-status/subhurd-gc's guarded checks.
subhurd_pid_live () {
  [ -f "$1" ] || return 1
  _sl_p=$(cat "$1" 2>/dev/null)
  case "$_sl_p" in ''|*[!0-9]*) return 1 ;; esac
  [ "$_sl_p" -gt 1 ] 2>/dev/null && kill -0 "$_sl_p" 2>/dev/null
}
