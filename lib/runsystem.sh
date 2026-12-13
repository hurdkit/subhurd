# subhurd-init hook retry: start pfinet as a child-proc citizen, mux gated (see
# subhurd-init.c).  Must precede rcS networking.
# Parent mux for nested children (full B): a second eth-multiplexer
# bridged to this subhurd's own eth0 device gives nested children
# their own L2 fabric (vdevs at /dev/eth0m/<n>) without touching the
# live pfinet above.  The parent's main pfinet also opens vdev 0
# (second --interface: devices only -- addresses go through the
# routing socket afterwards, because pfinet_bind is invoked during
# option parsing and a second -4/-6 bind to a fresh node EBUSYs in
# the observed Hurd build).  The 10.0.3.2 address and the nested
# routes are installed by subhurd-add prep from the TOP level over
# ssh; if this mux fails to start, nested adds fail loudly instead
# of falling back to the top fabric.  Active-only settrans (-a):
# the passive record on the overlay-owned /dev/eth0m node ERANGEs
# ("Numerical result out of range", observed live), exactly like
# the pfinet/null/random installs below.  --interface must be the
# absolute /dev/eth0 path: the bare name fails lookup from the
# mux's cwd (observed live).  Eth0 here is the boot -f mapping to
# the top-level mux slot, so frames for locally-addressed vdev
# MACs are suppressed from leaking upstream by the top mux.
# The mux and dual-interface pfinet are ONLY for mux hosts
# (depth <= 1 non-local boots): subhurd-boot writes
# /etc/subhurd-parent-mux only into such a child's upper.  Every
# other child (top-level depth-0 children, and depth-2+
# grandchildren such as parent-local records, whose own
# /dev/eth0m is their boot -f mapping to the parent's mux slot)
# must run the plain single-interface pfinet on eth0: with the mux
# hook a grandchild binds /dev/eth0m/0 in its own namespace (its
# boot -f slot device, not a gateway vdev), ifup configures an
# address pfinet never queued on (no sockets queued, banner
# connects hang pre-auth forever), and ICMP still answers via the
# promiscuous eth0 device, masking the breakage (measured live
# 2026-12-12: lk1 pfinet had {/dev/eth0m/0, eth0} with the address
# on the unqueued device).
if [ -f /etc/subhurd-parent-mux ]; then
for i in 1 2 3; do /usr/bin/settrans -a /dev/eth0m /hurd/eth-multiplexer --interface=/dev/eth0 </etc/hostname >>/var/log/nullhook.log 2>&1 && break; sleep 2; done
for i in 1 2 3; do /usr/bin/settrans -a /servers/socket/2 /hurd/pfinet -6 /servers/socket/26 --interface=/dev/eth0m/0 --interface=eth0 && break; sleep 2; done
else
for i in 1 2 3; do /usr/bin/settrans -a /servers/socket/2 /hurd/pfinet -6 /servers/socket/26 --interface=eth0 && break; sleep 2; done
fi
# Child-citizen pflocal on /dev/log: sshd-session's fork reauth of
# its log socket fd must rendezvous on the child's auth; a log
# socket served by the top level's (autostarted) pflocal wedges
# the fork forever.  Started here so it is parented by the child
# proc server with the child's auth (see ensure_pfinet_hook).
for i in 1 2 3; do /usr/bin/settrans -a /dev/log /hurd/pflocal && break; sleep 2; done
# Child-citizen null on /dev/null: every rc script redirects to
# /dev/null and forks with the fd held; fork reauth of a
# top-auth null protid would wedge on the child's auth.  Start
# it here (child proc/auth); settrans's own stdio is redirected
# to overlay regular files so null's setnullauth reauth
# completes through the overlay relay instead of against a
# top-level /dev/null protid.
/usr/bin/settrans -a /dev/null /hurd/null </etc/hostname >>/var/log/nullhook.log 2>&1
# Child-citizen random on /dev/random: autostarting it through
# the overlay wedges in the startup handshake (the fetch times
# out and every /dev/urandom open fails, so ssh-keygen -A in the
# urandom service finds no entropy and makes no host keys).
# Started here it is parented by the child proc like pfinet.
# /dev/urandom is a symlink to random, so one server serves both.
/usr/bin/settrans -a /dev/random /hurd/random --seed-file /var/lib/urandom/random-seed </etc/hostname >>/var/log/nullhook.log 2>&1
# Pre-run the rcS services the boot cannot do without: the rcS
# shell wedges in waitforjob at its first service (lost SIGCHLD
# wakeup under the child proc relay; SIGCHLD/SIGURG/thread-kick
# do not wake it, SIGINT kills the shell and skips the rest of
# rcS).  Doing networking + entropy + host keys here, in the
# runsystem shell whose sequential forks work, makes a wedged
# or killed rcS harmless: init still reaches runlevel 2 with
# eth0 configured and sshd able to load its host keys.  ifup
# is idempotent when rcS networking runs it again.
# DEPRECATED (proc relay fix, 3p/hurd 61f7e5b2): the lost wakeup
# is fixed upstream; retire this pre-run together with
# bash-as-sh in subhurd-init.c once the fixed proc ships in the
# deb/image payload and a dash A/B boot passes.
/sbin/ifdown -a >/var/log/nullhook.log 2>&1; /sbin/ifup -a >>/var/log/nullhook.log 2>&1
dd if=/dev/urandom of=/var/lib/urandom/random-seed bs=512 count=1 >>/var/log/nullhook.log 2>&1
/usr/bin/ssh-keygen -A >>/var/log/nullhook.log 2>&1
# sshd from here, not from rc2: the rc2 ssh service inherits
# init's console stdio (top-level term protids); sshd's privsep
# fork reauthenticates those fds against its INIT_PORT_AUTH
# (the child's), which never rendezvouses with the top auth the
# term server authenticates on, so the listener wedges pre-listen
# and dies with the service timeout.  With all three stdio fds
# redirected to overlay regular files, every reauth completes
# through the overlay relay.  The rc2 attempt then fails to bind
# and exits harmlessly.
setsid nohup /usr/sbin/sshd -D </etc/hostname >>/var/log/nullhook.log 2>&1 &
# Warm the child procfs (and its /hurd/magic fetch for
# /proc/self) now, while boot has slack: the first /proc/self
# lookup otherwise happens inside pam_loginuid at first
# login -- seconds after a gate child boots -- where the
# nested fetch races its startup handshake and PAM fails the
# session (observed: gate cycle logins rc254, MOTD only).
# Errors are inert (procfs may legitimately be wedged here;
# the watchdog below handles that case a few seconds later).
# DEPRECATED (proc relay fix, 3p/hurd 61f7e5b2): the wedge this
# warms against shares the lost-wakeup root cause; retire warmup
# and watchdog together once the fixed proc ships in the payload.
ls /proc/self >/dev/null 2>&1; cat /proc/self/cmdline >/dev/null 2>&1
# Procfs watchdog: the child procfs wedges in an auth rendezvous
# on /proc/self lookups from mountpoint/findmnt (typically the
# first such lookup per boot), blocking the helper and its rc
# script forever.  Killing procfs fails the lookup with an error
# the scripts tolerate, and procfs restarts on the next lookup.
# Only this child's procfs is visible (and killable) here.
# The trigger is exact argv0 match on the system mountpoint/
# findmnt helpers (in /usr/bin or /bin), NOT a substring search:
# a substring once matched this loop's own cmdline (killing
# procfs every cycle) and would kill procfs under a legitimate
# operator findmnt.  The $$ self-skip is kept as belt-and-
# braces: the loop is an sh whose argv0 is not a trigger, but
# skipping self also avoids reading our own cmdline in the scan.
# DEPRECATED (proc relay fix, 3p/hurd 61f7e5b2): see warmup note.
nohup sh -c 'while :; do sleep 10; for p in /proc/[0-9]*; do [ "${p#/proc/}" = "$$" ] && continue; c=$(tr "\0" " " <$p/cmdline 2>/dev/null); case "$c" in "/usr/bin/mountpoint "*|"/bin/mountpoint "*|"mountpoint "*|"/usr/bin/findmnt "*|"/bin/findmnt "*|"findmnt "*) for q in /proc/[0-9]*; do d=$(tr "\0" " " <$q/cmdline 2>/dev/null); case "$d" in "/hurd/procfs"*) kill -9 ${q#/proc/} 2>/dev/null;; esac; done;; esac; done; done' >/var/log/watchdog.log 2>&1 &
