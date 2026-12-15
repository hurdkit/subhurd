# subhurd

Tools for running ephemeral and persistent GNU/Hurd subhurds on one
top-level Hurd system (for example, in a single QEMU VM). Each subhurd's
root is a top-level overlayfs mount over the live top-level tree, with
writes going to a per-subhurd upper directory in a sealed store — no
per-subhurd disk images, and no second ext2fs interpreting the live
top-level blocks.

> **Note:** These tools target a GNU/Hurd environment. Building typically uses
> an `x86_64-gnu` cross toolchain, and runtime behavior (including subhurd
> boot, networking, and `tests/smoke.py`) must be validated on a target Hurd
> system.

## Quick start (on a target Hurd system)

Most runtime operations require root. Examples below assume the installed tools
are in `PATH`; if not, run them from `$SUBHURD_BASE/bin/`.

### 1. Build and install

On a build host with the required cross toolchain and Hurd sources:

```sh
make
make install DESTDIR=/path/to/stage
# copy/package the staged tree onto the target Hurd system
```

On the target Hurd system (if building there):

```sh
make
make install DESTDIR=/
```

`make install` installs the already built files from this tree. See
[Build and packaging](#build-and-packaging) and
[Install and configuration](#install-and-configuration) for details.

### 2. Configure before first use

- **Overlay artifacts (loose, in addition to the tools):**
  `/hurd/overlayfs` (overlayfs.static, built in `~/src/overlayfs`),
  a patch-0001 `ext2fs.static` (`--subhurd-root-port`; built by
  `make bootstrap` into `build/ext2fs.static.patched`), and a
  patch-0002 `startup` (overlay-auth registration;
  `build/startup.static.patched`).
  `subhurd-boot` fails loudly if `/hurd/overlayfs` is missing.
  `SUBHURD_OVERLAYFS` / `SUBHURD_BOOTSTRAP` override their locations.
- **Upper store:** per-subhurd state lives in
  `$SUBHURD_UPPER_STORE/upper/<name>` (default
  `/var/lib/subhurds/upper-store`), sealed at the store root; the
  overlay mounts at `$SUBHURD_OVERLAY_MNT/<name>`
  (`/var/lib/subhurds/mnt/<name>`).
- **Networking (required before first `subhurd-add`):** run `subhurd-net-setup`
  as root. It installs `/dev/eth0m` bridged to `/dev/vnet0` and writes a
  fallback script. Without it, `subhurd-boot` fails with
  `/dev/eth0m/<slot>: No such file or directory`. It does **not** automatically
  re-point the main `pfinet` translator. Re-pointing `pfinet` is manual, can
  interrupt connectivity, and should be done carefully in a maintenance window.
  See [Networking setup](#networking-setup).

### 3. Persistent subhurd example

Run `subhurd-net-setup` once before the first `subhurd-add` (see step 2).

```sh
subhurd-add demo
# prints an SSH command such as: ssh -p <port> localhost

subhurd-list
ssh -p <port> localhost

subhurd-status demo         # health check (sshd answering), exit 0 iff running
subhurd-stop demo           # stop, keeping upper/config/slot reservation
subhurd-start demo          # start again on the same slot/IP/port
subhurd-logs demo           # console + hook logs in one place
subhurd-console demo        # read-only attach to the boot console stream

subhurd-diff demo           # snapshot of changes (optional)
subhurd-export demo out.tar # package the changes as a tar (optional)
subhurd-apply demo out.tar  # replay them into a stopped subhurd
subhurd-snapshot demo v1    # copy a stopped upper to .snapshots/
subhurd-clone demo:STAMP fork1  # fork a snapshot into a new subhurd
subhurd-rename demo demo2   # rename a stopped subhurd
subhurd-config demo port=2210  # edit slot/ip/port on a stopped subhurd
subhurd-gc                  # reclaim orphaned ephemerals/uppers/slots

subhurd-del demo            # stop and remove the subhurd and its upper
```

Every management script accepts `--help`. Lifecycle (`stop` /
`start` / `restart`) preserves the upper, config and slot/IP/port
reservation; `status` probes the sshd banner (see [Management
scripts and state](#management-scripts-and-state)).

`subhurd-add` claims a slot, records configuration, boots the subhurd, and
waits for its SSH service. Names may contain lowercase letters, digits, and
dashes, and must not start or end with a dash.

### 4. Ephemeral gateway example

```sh
# on the target Hurd system, as root (runs in the foreground)
subhurd-gate -a 192.168.2.100 -p 9000
```

From a client, SSH to the gateway's listen address and port:

```sh
ssh -p 9000 <user>@192.168.2.100
```

Each incoming connection is served by a fresh ephemeral subhurd and torn down
when the session ends or times out. Omit `-a`/`-p` to use the default
`127.0.0.1:2222`. See [Ephemeral gateway](#ephemeral-gateway).

## Configuration environment variables

| Variable | Default | Used by |
|----------|---------|---------|
| `SUBHURD_BASE` | `/var/lib/subhurds` | all management scripts (`subhurd-add`, `subhurd-boot`, `subhurd-del`, `subhurd-diff`, `subhurd-list`, `subhurd-net-setup`) |
| `SUBHURD_UPPER_STORE` | `$SUBHURD_BASE/upper-store` | `subhurd-add`, `subhurd-del`, `subhurd-list`, `subhurd-diff`, `subhurd-gate` (sealed overlay store) |
| `SUBHURD_OVERLAY_MNT` | `$SUBHURD_BASE/mnt` | `subhurd-boot`, `subhurd-del`, `subhurd-gate` |
| `SUBHURD_OVERLAYFS` | `/hurd/overlayfs` | `subhurd-boot` (translator path) |
| `SUBHURD_BOOTSTRAP` | `$SUBHURD_BASE/bootstrap.img` | `subhurd-boot` (bootstrap image) |
| `SUBHURD_MAXSLOTS` | `63` | `subhurd-claim-slot` (via `subhurd-add`/`subhurd-clone`), `subhurd-gate`, `subhurd-config` (slot-edit range; ceiling 245) |
| `SUBHURD_SSH_TIMEOUT` | `120` | `subhurd-add` (seconds to wait for sshd) |
| `SUBHURD_PARENT_KEY` | `$BASE/parent.key` | `subhurd-add`, `subhurd-status`, `subhurd-top` (nested prep/probe ssh key; bootstrapped by `subhurd-add` on first nested use) |
| `SUBHURD_PROC_NS_SOCK` | `$BASE/<NAME>/pids/proc-ns.sock` (set by `subhurd-boot`) | `boot` (patch 0003 listener; unset = no socket) |
| `SUBHURD_NO_NS_SOCK` | unset | `subhurd-boot` (set = boot without the proc-ns socket capability) |
| `SUBHURD_INSPECTION` | `auto` | `subhurd-top` (`ssh` forces the splice-ssh fallback; unknown values warn and mean `auto`) |
| `SUBHURD_BOOT_TIMEOUT` | `60` | `subhurd-gate` (seconds to wait for sshd) |
| `SUBHURD_PARKED_MEM_MB` | `256` | `subhurd-gate` (MiB budget per parked subhurd) |
| `SUBHURD_BOOT` | `/var/lib/subhurds/bin/subhurd-boot` | `subhurd-gate -b` |
| `SUBHURD_TCPSPLICE` | `/var/lib/subhurds/bin/tcpsplice` | `subhurd-gate -S` |
| `SUBHURD_MASK_FILE` | unset | extra first-boot masks (`subhurd-boot`, `subhurd-gate -m`); see [Masking](#masking-identity-and-extra-files) |

The gatekeeper also accepts CLI flags `-d BASEDIR`, `-b BOOT`, `-S TCPSPLICE`
which override these variables for nonstandard installations.

## How it works

- **Overlay-backed root:** `subhurd-boot` starts the top-level overlayfs
  translator (`subhurd-overlay-mount`) over the live top-level tree with
  per-subhurd `upper/<name>`/`work/<name>` in the sealed store, then runs
  `boot --file-root=<mount> -T file <bootstrap.img>`. The bootstrap
  ext2fs is read-only; pid 1 (`subhurd-init`) seals the overlay port,
  applies masks into the upper only, and execs `/hurd/startup` through
  the overlay. Only the top-level ext2fs interprets the lower blocks.
  Because the upper shadows the lower, a file placed in a stopped
  subhurd's upper before first boot (e.g. a patched `/hurd/proc` at
  `upper/<name>/hurd/proc`) is what the child boots with, while the
  top-level system keeps its own copy — the way to test an essential
  server change in one subhurd without rebooting the host. Persistent
  uppers keep the shadow across reboots until `subhurd-del`.
- **Persistent subhurds:** `subhurd-add` claims a slot, records configuration
  under `$SUBHURD_BASE/<name>/`, starts a host-local forwarder, boots the
  subhurd, and waits for sshd.

```mermaid
sequenceDiagram
    participant Add as subhurd-add/boot
    participant Mnt as subhurd-overlay-mount
    participant Init as subhurd-init pid 1
    Add->>Mnt: seal upper store<br/>upper/NAME work/NAME
    Mnt-->>Add: mount point ready
    Add->>Init: exec boot --file-root=mnt/NAME<br/>bootstrap.img read-only<br/>boot-command starts pid 1
    Init->>Init: capture exec server<br/>before CRDIR switch
    Init->>Init: seal overlay port NULL parent<br/>install as CRDIR and CWDIR
    Init->>Init: apply masks copy-up<br/>marker /etc/subhurd-id last<br/>crash leaves upper unmarked
    Init->>Init: fresh-task exec<br/>/hurd/startup -f
    Note over Init: top-level ext2fs alone<br/>interprets lower blocks
```

<!-- Seal before any write, marker last: ordering is the security boundary. -->
- **Ephemeral access:** `subhurd-gate` accepts SSH connections and serves each
  one with a freshly prepared subhurd, using per-subhurd directory and slot
  state rather than a central registry.
- **Change inspection:** `subhurd-diff` walks the subhurd's upper
  directory (the modified-files tree; whiteouts become `.deleted`)
  to produce a snapshot of modified/added files and deleted paths.
  `subhurd-export NAME [FILE|-]` packages that tree as a tar
  (default `$BASE/<NAME>/export.tar`, `-` for stdout);
  `subhurd-apply NAME FILE|DIR` replays an export (or a diff tree)
  into a stopped subhurd's upper: entries replace same-path state,
  `.deleted` lines become whiteouts (opaque dirs seed
  `.wh..wh..opq`), and crafted archives (absolute/`..` paths,
  `.wh.*` file members, symlink escapes) are refused before
  anything is written.

```mermaid
flowchart TB
  subgraph Clients["Clients"]
    C1["Client A"]
    C2["Client B"]
    C3["Client C"]
    C4["Client D"]
  end

  subgraph Host["Top-level Hurd host"]
    subgraph Persistent["Persistent subhurds (examples)"]
      PMgmt["subhurd-add / list / del"]

      subgraph P1["Subhurd demo"]
        P1State[("demo config, slots, pids")]
        P1Delta[("upper/demo")]
        P1Fwd["tcpsplice localhost port"]
        P1Svc["Booted subhurd sshd"]
      end

      subgraph P2["Subhurd build"]
        P2Delta[("upper/build")]
        P2Fwd["tcpsplice localhost port"]
        P2Svc["Booted subhurd sshd"]
      end

      PMgmt --> P1State
      P1Fwd --> P1Svc
      P2Fwd --> P2Svc
    end

    subgraph Ephemeral["Ephemeral gateway"]
      Gate["subhurd-gate listen addr port"]

      subgraph E1["Session"]
        E1Delta[("upper/eph")]
        E1Bridge["tcpsplice bridge"]
        E1Svc["Ephemeral subhurd"]
      end

      Gate -->|"claim/boot bridge"| E1Bridge
      E1Bridge --> E1Svc
    end

    Base[("Shared live top-level root")]

    subgraph Inspect["Change inspection"]
      Diff["subhurd-diff upper"]
      Out[("Modified plus deleted")]
      Diff --> Out
    end
  end

  C1 -->|"ssh port localhost"| P1Fwd
  C2 -->|"ssh port localhost"| P2Fwd
  C3 -->|"ssh addr"| Gate
  C4 -->|"ssh addr"| Gate

  Base -->|"clean reads"| P1Svc
  P1Delta -->|"copy-up writes"| P1Svc
  Base -->|"clean reads"| P2Svc
  P2Delta -->|"copy-up writes"| P2Svc
  Base -->|"clean reads"| E1Svc
  E1Delta -->|"copy-up writes"| E1Svc
```

## Repository layout

- `src/subhurd-overlay-mount.c` - top-level overlayfs launcher: seals the
  upper store, creates `upper/<name>`/`work/<name>`, seeds whiteouts,
  starts `/hurd/overlayfs` on the mount point.
- `mkbootstrap.py` - builds the bootstrap ext2 image plus the patched
  `ext2fs.static`/`startup` artifacts (via `make bootstrap`).
- `src/subhurd-init.c` (+ `src/md5.c`, `src/hooks.c`, `src/masks.c`) -
  PID 1 wrapper for subhurds. On the first boot of an upper it applies
  identity/mask setup through the sealed overlay, then execs
  `/hurd/startup`; later boots of the same upper reuse its state.
  `masks.c` is the mask list, `hooks.c` the rc-script/translator
  editors, `md5.c` the in-process RFC 1321 hash.
- `src/subhurd-gate.c` (+ `src/gate-util.c`, `src/gate-boot.c`,
  `src/gate-config.h`) - ephemeral SSH gatekeeper that serves each
  incoming SSH connection with a fresh subhurd (default listen
  address `127.0.0.1:2222`). `gate-util.c` holds pure helpers,
  `gate-boot.c` boot/claim/teardown, `gate-config.h` the shared
  `struct gate_config`.
- `src/tcpsplice.c` - TCP splice helper for persistent forwarding (listen mode) and
  gatekeeper connections (stdio mode).
- `src/subhurd-proc-list.c` - libps helper driven by `subhurd-top`:
  contexts libps on a foreign proc handle (task2proc relay, or the
  patch-0003 namespace socket) and prints stock `ps -F hurd-long` rows.
- `tools/subhurd-add`, `tools/subhurd-del`, `tools/subhurd-list`,
  `tools/subhurd-boot`, `tools/subhurd-diff`, `tools/subhurd-export`,
  `tools/subhurd-apply`, `tools/subhurd-net-setup`, `tools/subhurd-teardown`,
  `tools/subhurd-stop`, `tools/subhurd-start`, `tools/subhurd-restart`,
  `tools/subhurd-status`, `tools/subhurd-top`, `tools/subhurd-logs`,
  `tools/subhurd-console`,
  `tools/subhurd-snapshot`, `tools/subhurd-clone`, `tools/subhurd-rename`,
  `tools/subhurd-config`, `tools/subhurd-gc`, `tools/subhurd-claim-slot` -
  management and runtime scripts (all accept `--help`).
- `lib/subhurd-lib.sh` - shared helpers sourced by every `tools/`
  script (storage roots, NAME validation, config readers, pid
  liveness); deployed to `bin/` alongside the tools.
- `lib/subhurd.boot` - boot script used by `boot` (runs `ext2fs` with
  `/hurd/subhurd-init` as the boot init program). `lib/runsystem.sh`
  is the runsystem hook embedded into `subhurd-init` at build time.
- `gen/` - generated headers (`run_hook.h`); gitignored build output.
- `tests/` - `smoke.py` (full-stack overlay gate on a throwaway VM)
  and `test-init.c` (host-side check for `subhurd-init` behavior).
- `patches/` - 0001 boot `--file-root` + libdiskfs
  `--subhurd-root-port` forwarding, 0002 startup
  overlay-auth registration (cross-auth relay), 0003 boot
  namespace-port handoff for `subhurd-top`. See `patches/README`.
- `proc` patches live ONLY in the standalone hkproc repo
  (`~/src/hkproc`): `hurdkit-4/3p/hurd` is read-only for headers
  and must not accumulate proc commits. Rebase hkproc by
  re-copying pristine `proc/` from Hurd `origin/master` and
  replaying its commits (see hkproc README).

## Prerequisites

### Build

- An `x86_64-gnu` cross toolchain (default: `$(HOME)/opt/x86_64-gnu`)
- A local Hurd source tree for headers and libstore sources (default:
  `$HURDKIT_DIR/3p/hurd`, read-only for proc; proc patches are
  developed in hkproc, see Layout)
- Host tools: `make`, `cc`, `sh`, `file`; for packaging: `dpkg-deb` and
  `dpkg --print-architecture`

Override defaults with `make PREFIX=/path HURDKIT_DIR=/path (or HURD=/path)`.

### Runtime (target Hurd system)

- Root access for installation and for booting/managing subhurds
- Hurd boot/runtime tools used by the scripts (`boot`, `settrans`, networking
  translator/multiplexer support)
- Common utilities such as `bash`/`sh`, `coreutils` (including `md5sum`),
  `awk`, `sed`, `ps`, and networking tools
- `subhurd-diff` uses plain `find`/`cp -a`/`showtrans` over the upper

## Build and packaging

```sh
make            # cross-build tools, bootstrap image, syntax-check scripts
make check      # host-side checks (build/tests/*, sh -n, ELF listing)
make bootstrap  # rebuild bootstrap.img + patched ext2fs/startup artifacts
```

`make` and `make check` do not boot or run subhurds. Built binaries target the
Hurd environment, not the build host.

```sh
make deb        # build build/subhurd-tools_<version>_<arch>.deb
```

The payload is Hurd ELF regardless of build host, so the package
architecture defaults to `hurd-amd64`. Override with `DEB_ARCH=` only if
the target's `dpkg --print-architecture` reports a different name.
Install inside the VM with `dpkg -i build/subhurd-tools_*.deb`, or
extract its payload (`dpkg-deb -x`, as the smoke harness does: a full
`dpkg -i` currently wedges the Hurd guest under dpkg's task churn —
known proc fragility — even with `--no-triggers`). `make smoke
--no-deb` falls back to copying loose files. The package installs
the same tree as
`make install`: tools under `/var/lib/subhurds/bin/`, the boot script
at `/var/lib/subhurds/subhurd.boot`, and the pid-1 wrapper at
`/hurd/subhurd-init`.

## Install and configuration

### Install

Install on the top-level Hurd system, or stage into a directory:

```sh
make install DESTDIR=/              # install on the target system
make install DESTDIR=/path/to/root  # stage files
```

`make install` installs the already built files from this tree (run `make`
first), including `bootstrap.img`. It does NOT install overlayfs, the
patched `ext2fs.static`, or the patched `startup` — those are loose
artifacts deployed separately (see Configure).

Installed commands are placed in `$SUBHURD_BASE/bin/` and are not added to
`PATH` automatically.

### Runtime state and paths

Subhurd state is stored under `$SUBHURD_BASE` as directories and files (no
central registry):

- `bin/` - installed tools and scripts
- `.slots/` - slot claim markers used to allocate subhurd slots
- `subhurd.boot` - boot script used by `boot`
- `<name>/` - per-subhurd state (`config`, `pids/`, optional
  `extra-mask`; `modified/` may appear here)
- `upper-store/upper/<name>`, `upper-store/work/<name>` - the overlay
  upper/work for each subhurd
- `mnt/<name>/` - overlay mount point (translator target)
- `bootstrap.img` - read-only bootstrap ext2 image (pid-1 carrier)
- `net-fallback.sh` - fallback script written by `subhurd-net-setup` (after it
  is run)

`/hurd/subhurd-init` is installed as the subhurd PID 1 wrapper.

### Upper store and mount points

Before starting subhurds, the overlay store must be reachable:
`subhurd-overlay-mount` creates `$SUBHURD_UPPER_STORE` (default
`/var/lib/subhurds/upper-store`) and seals its root port; per-subhurd
`upper/<name>`/`work/<name>` live under the seal, and the mount point
is `$SUBHURD_OVERLAY_MNT/<name>`. `SUBHURD_BASE` overrides the
`/var/lib/subhurds` state directory used by all the scripts. There is
no base-device setting (the lower is the live top-level tree).

**Sharing directories with the top level.** The lower is the live
top-level `/`, so reads are shared live: a path the child has not
written still resolves to the top level's current file, and
top-level changes are visible inside the child immediately. The
first write to a merged path copies it up into the child's upper
(regular files, symlinks, devices, FIFOs — and, for translated
nodes, the passive translator *record*, so both levels run their
own instance of the service). After copy-up the two levels
diverge: bidirectional writable sharing of one directory is not
supported — use the upper for child-owned state and top-level
writes for data the child should observe, or mask paths the child
must not see at all (see [Masking](#masking-identity-and-extra-files)).

```mermaid
graph LR
    Lower["Lower: live top-level root<br/>only ext2fs interpreting blocks"]
    Upper["Upper: sealed store<br/>upper/NAME child-owned"]
    Child["Child merged view<br/>after copy-up levels diverge<br/>no bidirectional writable sharing"]
    Lower -->|"unwritten reads shared live<br/>top changes visible now"| Child
    Child -->|"first write copies up<br/>file symlink device fifo<br/>translated record too"| Upper
```

### Networking setup

`subhurd-net-setup` prepares bridged subhurd networking via an Ethernet
multiplexer:

```sh
subhurd-net-setup
```

Run it as root on the target Hurd system. It installs `/dev/eth0m` bridged to
`/dev/vnet0` and writes `$SUBHURD_BASE/net-fallback.sh`.

By default it only **prints** a candidate re-point command for each
discovered `pfinet` node, for review. Re-pointing the main `pfinet`
translator to `/dev/eth0m/0` is a connectivity-affecting step: run
`subhurd-net-setup --apply` inside a maintenance window (detached,
e.g. under `nohup`, since it drops the live SSH session) to execute
the proven sequence — preserve the live flags via `fsysopts`, stop
sshd, `settrans -cgf`, verify gateway ping, restart sshd. Inspect
the current translator with tools such as `fsysopts` and
`/hurd/pfinet --help` if you prefer to re-point by hand.

Persistent subhurds created by `subhurd-add` are reached through a host-local
forwarded SSH port; subhurd networking still needs to be correctly configured
for the subhurds to boot and provide services as expected.

## Usage

### Persistent subhurds

```sh
subhurd-add NAME [--ip IP] [--port PORT]
subhurd-list
subhurd-del NAME
```

- **Names:** may contain lowercase letters, digits, and dashes, and must not
  start or end with a dash.
- **`subhurd-add`:** claims an available slot, records state under
  `$SUBHURD_BASE/<name>/`, starts forwarding, boots the subhurd, and waits
  for its SSH service. By default the slot determines the subhurd's mux
  interface, IP address, and host-local SSH forward port; `--ip` and `--port`
  override the IP address and forwarded port. Slot `N` maps to mux
  interface `eth0m/N`, IP `10.0.2.(N+10)`, and splice port `2200+N`
  (slot 1 → `10.0.2.11`:2201, slot 2 → `10.0.2.12`:2202, …). Slot 5 is
  **never allocated**: it would map to `10.0.2.15`, the top-level
  guest's own address on `eth0m/0`, where a subhurd would be
  unreachable (connections always land on the top level). Allocation
  in both `subhurd-add` and `subhurd-gate` skips it.

```mermaid
flowchart LR
    S["Slot N claimed<br/>mkdir .slots/N atomic"] --> M["eth0m/N<br/>10.0.2.(N+10)<br/>splice 2200+N<br/>--ip/--port override on fabric"]
    M --> X{"N = 5?"}
    X -->|"would be 10.0.2.15<br/>top-level guest IP"| SKIP["Never allocated<br/>skipped in add and gate"]
    X -->|otherwise| LIVE["Boots reachable<br/>stale reclaim on next add"]
    classDef refused fill:#f8d7da,stroke:#842029,color:#58151c
    class SKIP refused
```
- **Idempotence:** if a subhurd is already running, `subhurd-add` reports its
  SSH port; if it exists but is stopped, it is started without being recreated.
- **Connection:** on success, `subhurd-add` prints an SSH command such as
  `ssh -p <port> localhost`. The forwarded port listens on all guest
  interfaces (`0.0.0.0`, so QEMU slirp hostfwd delivering to the guest's
  `10.0.2.15` can reach it, not only in-guest loopback) and connects to
  the subhurd's SSH service. That port is *inside* the VM
  (guest `tcpsplice`); to reach it from the host, forward it through
  QEMU at launch with hurdkit's `HOSTFWDS`, e.g. for slot 1 (port 2201):

  ```sh
  # host-side, before starting the VM (hurdkit-4, p384 guest keys):
  HURDKIT_DIR=$HOME/src/hurdkit-4
  NAME=subhurdtest SSH_PORT=5656 HOSTFWDS="2201:2201" DAEMONIZE=1 \
    WAIT_SSH=90s bash $HURDKIT_DIR/scripts/hurd_vm.sh virtio
  # then, from the host:
  ssh -p 2201 -i $HURDKIT_DIR/img/keys/root_p384 root@127.0.0.1
  ```

  Without a matching `HOSTFWDS` entry the splice port is reachable
  only from inside the guest.
- **Startup timeout:** if the subhurd's SSH service does not answer within the
  startup timeout, `subhurd-add` exits with an error. Inspect recorded state and
  clean up with `subhurd-del NAME` if needed.
- **`subhurd-list`:** reports entries from per-subhurd `config` files and shows
  a PID-based state (`running` / `stopped` / `stale`), not a full health
  check. Only the boot pid counts as running (a live splice alone no longer
  does). A `stale` entry’s slot (`.slots/<n>`) is reclaimed automatically by the
  next `subhurd-add` that needs a free slot; restart a stale subhurd
  with `subhurd-add NAME` (no recreation), or remove it with
  `subhurd-del NAME`.
- **Lifecycle `stop` / `start` / `restart`:** `subhurd-stop NAME` stops
  NAME via the shared teardown order but preserves its upper, config
  and slot/IP/port reservation (writing a `$BASE/<NAME>/stopped`
  marker); `subhurd-start NAME` restarts it in place on the same
  reservation (`subhurd-add NAME` does the same). Ephemeral (`eph-*`)
  subhurds are gate-owned and refused.
- **`subhurd-status NAME`:** health check distinct from `list`'s
  pidfile guess: reports slot/IP/port, boot/splice/overlay liveness
  and whether sshd answers (banner probe), with state
  `running` / `degraded` (boot live, sshd silent) / `stale` /
  `stopped`. Exits 0 only when running. Also prints top-level
  resource facts: `upper-kib`, `quota-kib`, `pids`, `age-s`, and a
  one-read `hostload` context line.
- **`subhurd-top NAME [-n N] [--interval S]`:** per-subhurd
  task/CPU/RSS table (`ps -F hurd-long` shape) sampled from the top
  level by `subhurd-proc-list`. Attempt order: namespace socket
  (patch 0003:
  `boot` hands a `COPY_SEND` of its `task_notification_port` over
  `$BASE/<NAME>/pids/proc-ns.sock`, exported by `subhurd-boot` as
  `SUBHURD_PROC_NS_SOCK`; works with the subhurd's sshd down, and
  on stock proc too -- it is flavour-blind) ->
  proc task2proc relay (no-socket boots only, and only when the
  subhurd's proc is hkproc: `subhurd-init` records the flavour in
  `/etc/subhurd-proc` each boot, and stock/unknown disables the
  relay entirely because its apparent success can be a
  top-census false positive -- stock `getallpids` ignores its
  handle, so `(via top)` rows may be the *top-level* census when
  boot happens to be top-known, hence ns first) -> one bounded
  splice ssh inside (`SUBHURD_INSPECTION=ssh` forces this).
  Headers say `(via top)`,
  `(via ns)`, or `(via ssh-fallback)`. Subhurd tasks are citizens
  of the subhurd proc server, so top-level `ps` alone never sees
  them. The socket right is a full Process-RPC capability into the
  inner proc server -- trusted by the same 0700 `pids/` permissions
  as `$BASE/parent.key`; treat it that way. `eph-*` names refused.
- **`subhurd-logs NAME` / `subhurd-console NAME`:** one accessor for
  the scattered logs. `subhurd-boot` now appends the boot console
  stream to `$BASE/<NAME>/console.log` (subhurd-init's diagnostics go
  there, not the shared top-level console); `subhurd-logs` prints
  that plus the child's hook logs (`var/log/nullhook.log`,
  `watchdog.log` read under the overlay mount) and the top-level gate
  log. `subhurd-console` is a read-only live attach (tail) to the
  same stream; input is not forwarded (SSH remains the interactive
  path).
- **Data management:** `subhurd-snapshot NAME [LABEL]` copies a
  *stopped* upper to `$BASE/.snapshots/<NAME>/<stamp>/` (`--list`
  shows stamps; running subhurds are refused so the copy is never
  torn). `subhurd-clone SRC|NAME:STAMP NEW` forks an upper into a
  new persistent subhurd with its own slot/IP/port (identity marker
  dropped, so the clone re-identifies on first boot; stopped until
  started). First boot after a clone occasionally wedged sshd
  sessions (auth succeeds, channel dies empty) before the
  banner-gated add poll; fresh clones now log in first-try, and
  one `subhurd-stop`/`start` warm cycle clears any recurrence.
  Copies exclude live translator/runtime
  dirs (`proc/`, `servers/`, `run/`). `subhurd-rollback` in this
  sense is: stop, replace the
  upper with a snapshot's `upper/` copy, start.
  `subhurd-rename OLD NEW` moves a stopped subhurd (dir, upper,
  work, config name). `subhurd-config NAME [KEY=VALUE]` shows or
  edits `slot`/`ip`/`port`/`quota`/`layer-timeout` on a stopped
  subhurd (slot moves claim atomically). `layer-timeout=<seconds>`
  bounds each RPC into a layer (a hung layer fails `ETIMEDOUT`
  instead of wedging lookups under node locks); 0 = unbounded. `subhurd-gc [--dry-run]` reclaims orphaned gate
  ephemerals, unowned uppers and unclaimed slots; persistent stale
  subhurds are reported, never deleted. Uppers may carry a recorded
  quota (`subhurd-config NAME quota=…`); `subhurd-list` shows sizes
  and warns when an upper exceeds its cap (writes then fail
  `EDQUOT` at the overlay).
- **Nested boots:** `subhurd-add NAME --parent PARENT` boots NAME
  over PARENT's merged overlay root via explicit `--lowerdir` (own
  upper/slot; `parent` + `depth` recorded in config). Each parent
  runs its own eth-multiplexer on its `eth0` and a dual-interface
  pfinet (installed by the runsystem hook), so nested children get
  their own subnet behind the parent: `10.0.3.(slot+10)`, gateway
  `10.0.3.2` on the parent's mux. The child's `eth0` binds the
  parent vdev for its slot (resolved through the parent mount at
  boot). Example::

    subhurd-add demo
    subhurd-add worker --parent demo
    # worker is nested over demo's root on 10.0.3.(slot+10): from
    # inside demo (ssh -p <demo-port> localhost) ssh root@<worker-ip>.
    # config: cat $BASE/worker/config   (parent demo, depth 1)

  Reachability is uniform at every depth (`ssh -p <port>
  localhost` from the top level, like a top-level subhurd): the
  child's top-level splice lands on a relay splice running
  inside its parent (per-child port `3200+slot`), chained through
  each ancestor, and `subhurd-status` probes the splice port
  (with a parent-ssh fallback). Login from inside the parent
  (`ssh root@<ip>` over the fabric) still works. Depth to 3 is
  supported (`10.0.(2+depth).x` fabrics); a nested child can
  itself be a parent. Prep needs the parent SSH key at
  `$BASE/parent.key` (bootstrapped by `subhurd-add` itself on
  first nested use -- generated ecdsa-384 and authorized in the
  caller's `authorized_keys`, inherited by later-booted parents;
  a parent already running needs a restart to pick up a newly
  generated key. Nested adds still fail loudly without a
  reachable ancestor chain or the parent mux). Gate ephemerals
  cannot be parents. A nested child whose ancestor chain is down
  is unreachable from the top level even though the child itself
  may be healthy behind its parent.
  Lifecycle guards: `subhurd-del`/`subhurd-stop`/`subhurd-rename`
  refuse a recorded parent (stop only while a child is live),
  and `subhurd-config` refuses slot/ip edits on nested children.

```mermaid
graph LR
    Top["Top level<br/>ssh -p child-port localhost"]
    Parent["Parent subhurd<br/>mux eth0, gateway on parent mux<br/>fabric 10.0.(2+depth).x"]
    Child["Nested child<br/>own upper and slot<br/>eth0 binds parent vdev<br/>ancestor down: unreachable<br/>from top even if healthy"]
    Top -->|"top splice<br/>lands on relay"| Parent
    Parent -->|"relay splice<br/>3200+slot per child"| Child
```

<!-- Reachability chains through each ancestor splice; depth to 4. -->
- **Layering without nested boots:** upper-level composition from the
  top level, e.g.::

    subhurd-stop base
    subhurd-snapshot base v1
    subhurd-clone base:$(subhurd-snapshot --list base | head -1) mid
    subhurd-start mid
    # ... use/customize mid ...
    subhurd-stop mid
    subhurd-snapshot mid v2
    subhurd-clone mid:$(subhurd-snapshot --list mid | head -1) leaf
    subhurd-start leaf   # leaf is its own top-level subhurd

  Each level there is a sibling top-level subhurd. True nested
  booting (full B, depth to 4 with top-level reachability) is
  above.
- **`subhurd-del`:** stops the boot/splice helpers, goaways the overlay
  mount (`settrans -g`, overlay pid as backstop), removes the subhurd's
  directory AND its `upper/<name>`+`work/<name>`, and releases its slot.
  This discards the subhurd's changes.

### Ephemeral gateway

`subhurd-gate` accepts SSH connections and serves each one with a fresh
ephemeral subhurd (torn down when the session ends or the idle timeout is
reached). Run it on the target Hurd system as root, in the foreground.

By default it listens on `127.0.0.1:2222` and keeps a warm pool of parked
subhurds ready to reduce connection latency.

```mermaid
sequenceDiagram
    participant C as SSH client
    participant G as subhurd-gate parent
    participant H as Handler fork
    participant P as Parked pool
    participant E as Ephemeral subhurd
    C->>G: connect
    Note over G: admin gates first, no boot burned<br/>allowlist, rate limit, hello timeout 30s
    G->>H: fork handler<br/>if gates pass
    H->>P: claim parked by rename<br/>parked to busy, probe sshd
    alt no parked subhurd, or claim fails
        Note over H,E: cold path only: claim slot<br/>cap reached or no slot: refuse<br/>client retries, cold-boot one retry
        H->>E: cold-boot on demand
    end
    H->>E: splice client to sshd<br/>one re-splice retry
    E-->>C: session
    Note over H,E: teardown on splice exit,<br/>client hangup, idle timeout 7200s,<br/>or boot death
    Note over G,H: SIGTERM drains concurrently<br/>stop accepting, kill refill,<br/>wait for handlers, exit
```

<!-- Cheap gates refuse before any boot; warm claim hides boot latency. -->

# Listen on a specific address and port
subhurd-gate -a 192.168.2.100 -p 9000
```

To connect through the gateway, SSH to its listen address and port:

```sh
ssh -p 9000 <user>@192.168.2.100
```

Common options:

- `-a ADDR` - listen address (default `127.0.0.1`)
- `-p PORT` - listen port (default `2222`)
- `-c CAP` - maximum concurrent ephemeral subhurds
- `-k POOL` - number of parked (pre-booted) subhurds to keep warm; if omitted,
  a value is derived automatically. With `POOL > 0` a refill loop boots
  ephemerals ahead of demand and marks each `pids/parked`; an incoming
  connection claims one by atomic rename (`pids/parked` → `pids/busy`),
  probes its SSH service, and splices to it — a warm claim answers in
  well under a second versus tens of seconds for a cold boot. A parked
  subhurd whose SSH never answers is torn down and the next is tried;
  if none is parked, the connection cold-boots on demand. Ephemeral
  names are unique per boot (`eph-<pid>-<time>-<counter>`) so concurrent
  cold boots and refills cannot collide.
- `-t SECONDS` - idle timeout before an ephemeral subhurd is torn down
- `-d BASEDIR`, `-b BOOT`, `-S TCPSPLICE` - override the base directory and
  helper paths for nonstandard installations (also `SUBHURD_BASE`,
  `SUBHURD_BOOT`, `SUBHURD_TCPSPLICE` env vars)
- `-m MASKS` - extra first-boot mask list applied to every ephemeral
  subhurd (also `SUBHURD_MASK_FILE`); see [Masking](#masking-identity-and-extra-files)
- `-A ALLOWLIST` - comma-separated IPv4/prefix allowlist
  (`SUBHURD_GATE_ALLOWLIST`); non-listed sources are refused before any
  boot is burned. Empty allows all.
- `-r PERMIN` - per-source connects/minute budget (0 = off,
  `SUBHURD_GATE_RATELIMIT`), beyond the global `-c` cap.
- `-e HELLO` - seconds to wait for the client's first bytes before
  dropping a connect-and-hold (default 30, `SUBHURD_GATE_HELLO_TIMEOUT`):
  a silent probe no longer burns a cold boot until idle timeout.
- `-h` - usage.

SIGTERM/SIGINT drains the gate (stops accepting, kills refill, waits
for live handlers, exits) instead of orphaning them. A status dump
(`$BASE/.gate-status`, refreshed on claim/teardown) lists ephemerals
with slot/IP/state. Parked-claim splice failures retry once
(re-probe + re-splice).

The gateway defaults to localhost; expose it on another address/port only when
you intend to accept connections there.

### Masking identity and extra files

On a fresh upper's first boot, `subhurd-init` replaces the top level's
identity files through the sealed overlay (hostname, machine-id, network
config, locked passwords, fresh SSH host keys). Later boots of the same
upper skip this, so persistent subhurds keep their identity.

**Ordering is load-bearing.** `subhurd-init` first seals the overlay
root port (NULL parent: `..` at `/` stays at `/`, so the child cannot
escape to the top level by path), installs it as CRDIR+CWDIR, and
only then writes any mask. Every mask write therefore resolves
through the overlay and copies up into the child's upper; the top
level's files are never modified. The completion marker
(`/etc/subhurd-id` in the upper) is written **last**, so a crash
mid-mask leaves the upper unmarked and the next boot re-applies the
full list instead of skipping a half-masked identity.

Built-in masks and replacements (first boot only):

- `/etc/hostname`, `/etc/machine-id` — child's own identity
- `/etc/network/interfaces`, `/etc/hosts` — child's slot addressing
- `/etc/fstab` — emptied (the top-level root device does not exist
  as a devnode inside the child)
- `/etc/shadow`, `/etc/gshadow` — rewritten locked (derived from
  passwd/group); password auth is refused, the harness key is the
  only way in
- `/etc/shadow-`, `/etc/passwd-`, `/etc/gshadow-`, `/etc/group-`
  backups — truncated when present (image-dependent leftovers of
  top-level password edits)
- `/home` — whiteouted in the upper, so top-level home directories
  are invisible inside the child
- `/root/.ssh` created `0700`, `authorized_keys` forced `0600`
- `/etc/ssh/ssh_host_*` — deleted top-level host keys; the child
  generates its own (`ssh-keygen -A` hook)
- `/var/lib/subhurds/upper-store`, `/var/lib/subhurds/mnt` —
  whiteouts seeded by the launcher on fresh uppers, hiding the
  sealed store and sibling mount points from the child

Anything else readable in the lower (binaries, libraries, the rest
of `/etc`, `/usr`, …) is shared read-only until the child writes it,
at which point the overlay copies it up (see
[Sharing directories](#upper-store-and-mount-points)). Mask anything
sensitive beyond the built-in list with `--mask-file` below.

You can additionally truncate operator-chosen files to empty in the
subhurd (the base image keeps its copy) with a mask list — one absolute
path per line, `#` comments and blank lines ignored:

```sh
# /path/to/masks.txt
# hide a top-level secret from this subhurd
/root/.top-level-secret
/etc/some-top-level-config
```

```sh
subhurd-add demo --mask-file /path/to/masks.txt
# or, for every ephemeral subhurd:
subhurd-gate -m /path/to/masks.txt
# or via the environment for direct subhurd-boot runs:
SUBHURD_MASK_FILE=/var/lib/subhurds/demo/extra-mask subhurd-boot demo 1 10.0.2.11
```

`subhurd-add` copies the list to `$SUBHURD_BASE/<name>/extra-mask`
because `subhurd-init` reads it *inside* the subhurd, through the overlay
merged view. Masks apply on first boot only. Missing, non-absolute, or
refused paths (boot-critical files such as `/etc/init.d/urandom`,
`/etc/subhurd-id`, and anything under `/proc`, `/sys`, `/dev`) are
logged and skipped — a bad entry never blocks boot.

### Inspecting changes

```sh
subhurd-diff NAME [OUTDIR]
```

- Walks the subhurd's overlay upper (default output:
  `$SUBHURD_BASE/<name>/modified`): every upper file/dir/symlink is
  copied out at its original path.
- Records whiteouts (deleted paths) in `<OUTDIR>/.deleted`, never copied;
  opaque dirs note their path there contents-wise.
- No base device needed (the upper is walked directly).
- `subhurd-export NAME [FILE|-]` packages the same tree as a tar
  (default `$BASE/<NAME>/export.tar`; `-` writes to stdout). The
  tar carries modes, ownership, symlinks, fifos and devices, so an
  export is byte-faithful where a plain tree is best-effort.
- `subhurd-apply NAME FILE|DIR` replays an export tar (or a diff
  tree) into NAME's *stopped* upper: entries replace same-path
  state (merge, not atomic; re-apply is idempotent), `.deleted`
  lines become chrdev-0:0 whiteouts (trailing-`/` lines seed
  `.wh..wh..opq`), and absolute/`..` paths, `.wh.*` file members
  and symlink-ancestor escapes are refused before anything is
  written. Snapshot the target afterwards (`subhurd-snapshot`)
  to record the applied state.

```mermaid
flowchart TD
    U["Overlay upper<br/>upper/NAME"] --> D["Walk upper"]
    D -->|"files dirs links"| OUT["modified tree<br/>at original paths"]
    D -->|"chrdev 0:0 whiteouts"| DEL[".deleted manifest<br/>never copied"]
    OUT --> EXP["subhurd-export<br/>tar faithful modes owners"]
    EXP --> APPLY["subhurd-apply<br/>stopped upper only"]
    APPLY -->|"tar: validated extract<br/>tree: used as-is"| V{"Validate every entry<br/>absolute, dotdot, wh files<br/>symlink escapes?"}
    DEL -. "manifest input to apply" .-> APPLY
    V -->|"any escape: refuse all<br/>before any write"| REFUSE["Refused<br/>nothing written"]
    V -->|clean| WRITE["Replay merge<br/>deleted become whiteouts<br/>opaque seed .wh..wh..opq"]
    classDef refused fill:#f8d7da,stroke:#842029,color:#58151c
    class REFUSE refused
```

### Low-level forwarding helper

`tcpsplice` is the lower-level forwarding helper used by subhurd tooling. It
can also be run directly for debugging or custom forwarding:

```sh
# Accept connections on one address/port and forward each to a target
tcpsplice -l <listen-ip:port> <target-ip:port>

# Connect to a target and splice it with stdin/stdout
tcpsplice <target-ip:port>
```

## Troubleshooting

- **`subhurd-boot: overlayfs translator not found`:** deploy
  `overlayfs.static` to `/hurd/overlayfs` (or set `SUBHURD_OVERLAYFS`).
- **Child hangs after `still waiting for: none!`:** the guest's stock
  `/hurd/startup` cannot reauth through the overlay (cross-auth
  rendezvous). Deploy the patch-0002 `startup.static.patched` to
  `/hurd/startup` (see `make bootstrap`).
- **`subhurd-add` times out waiting for SSH:** verify `/hurd/overlayfs`
  and the patched servers are deployed, networking/mux/pfinet setup, and
  that the subhurd can boot and provide an SSH service. Check the
  subhurd's state under `$SUBHURD_BASE/<name>/` and clean up with
  `subhurd-del NAME` if needed.
- **`subhurd-list` shows `stale`:** recorded processes are no longer running.
  Inspect the subhurd's directory if you need to preserve data, then remove it
  with `subhurd-del NAME`.
- **"No free slots" / cannot create subhurds:** remove unused subhurds, check
  for stale entries, and ensure the system has sufficient runtime resources for
  additional subhurds. The gatekeeper may also reject connections when at
  capacity. The slot pool defaults to 63; override with `SUBHURD_MAXSLOTS`
  (must be set consistently for `subhurd-add` and `subhurd-gate`, and within
  the gate's compile-time ceiling of 245).
- **`subhurd-diff` fails or produces incomplete results:** for overlay
  confirm `$SUBHURD_UPPER_STORE/upper/<name>` exists.
- **Gateway unreachable:** confirm `subhurd-gate` is running, check the listen
  address/port (`-a`/`-p`), client reachability to that address, and that
  subhurd networking and required runtime resources are available.
- **Network issues after setup:** `subhurd-net-setup` writes
  `$SUBHURD_BASE/net-fallback.sh` and does not re-point `pfinet`
  automatically. Review the fallback script and the manual `pfinet` steps
  carefully before making live translator changes.

## Status and limitations

### Implemented

- Overlay-root boot path: `subhurd-overlay-mount` launcher (sealed
  store, whiteout seeding), `boot --file-root` + libdiskfs forwarding
  (patch 0001), bootstrap image (`mkbootstrap.py`), pid-1 seal handoff
- Subhurd init wrapper, boot script, gatekeeper, TCP splice helper, and
  management scripts (add/del/list/diff over the upper store)
- Per-subhurd resource sampling: `subhurd-status` resource fields,
  `subhurd-top` + `subhurd-proc-list` (proc relay on hkproc only,
  patch-0003 namespace socket, splice-ssh fallback; stock proc
  degrades to ns/ssh with a notice from `subhurd-add`)
- hkproc proc hardening (standalone repo): bounded cross-namespace
  relays with per-thread watchdog slots, capped abandon workers,
  and a per-namespace cooldown so a wedged census fails fast
- Installation layout and Debian packaging target

### Host-checked

- `make check` runs the host suites (`build/tests/test-init`,
  `build/tests/test-init-helpers`, `build/tests/test-gate`), shell
  syntax checks, and verifies built artifacts
- Host-side checks exercised so far include `subhurd-init` md5sum plumbing,
  `tcpsplice` listen/stdio and refused-target behavior, gatekeeper refusal and
  boot-failure teardown paths, and `subhurd-diff` behavior over overlay uppers

### Requires validation on a target Hurd system

- Running `tests/smoke.py` (overlay integration gate) in the target
  environment
- Actual subhurd boot and SSH connectivity
- First-boot identity/mask application and reuse behavior for persistent
  subhurds
- Gatekeeper lifecycle and capacity behavior under real load
- Isolation guarantees and long-running behavior
- Network multiplexer setup and manual `pfinet` re-pointing on a live system

### Known caveats

- Default slot-derived network and port assignments can be overridden for IP
  and host port when adding a subhurd, but slot/mux mapping remains part of the
  current scripts.
- `subhurd-diff` is a snapshot workflow over the upper; run it while
  the subhurd is stopped for a consistent tree.
- Network reconfiguration is sensitive: `subhurd-net-setup` prepares the
  multiplexer and fallback script, but the main `pfinet` re-point must be done
  manually and verified carefully.
- The ephemeral gateway defaults to listening on `127.0.0.1`; expose it on
  another address/port only when you intend to accept connections there.
- `subhurd-add` and the gatekeeper depend on available slots and runtime
  resources; creation can fail if slots are exhausted or a subhurd cannot boot
  or answer SSH in time.
- Built binaries target Hurd; runtime behavior cannot be fully exercised on a
  non-Hurd build host.
- Cross-auth reauth through the overlay is relayed by the overlay
  itself (reauth.c: fsys_init-registered child auth handle): child
  forks/execs complete against the child's auth. See the overlay
  plan's cross-auth section.
- Overlay nodes carrying a live active translator are retained while
  the translator lives (by design — the node IS the translator's
  home); teardown of retained nodes on translator death is a pending
  follow-up, with `settrans -g` + kill as the current backstop.
