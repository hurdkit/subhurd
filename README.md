# subhurd

Tools for running ephemeral and persistent GNU/Hurd subhurds on one
top-level Hurd system (for example, in a single QEMU VM). Subhurds share one
base disk or device through a copy-on-write delta store, avoiding per-subhurd
disk images.

> **Note:** These tools target a GNU/Hurd environment. Building typically uses
> an `x86_64-gnu` cross toolchain, and runtime behavior (including subhurd
> boot, networking, and `tests/test-delta`) must be validated on a target Hurd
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

- **Delta store support:** `boot` must recognize `delta` as a store type.
  Apply `patches/0001-libstore-delta-store.patch` to the Hurd source tree and
  rebuild `boot`/`ext2fs.static` before running `subhurd-boot`; otherwise
  `boot` rejects `delta: Invalid argument to --store-type`.
- **Base root device:** `subhurd-boot` uses `dev:hd0s1` as the base store by
  default; override with `SUBHURD_BASEDEV` (and the state directory with
  `SUBHURD_BASE`) to match your system. `subhurd-diff` defaults to
  `/dev/hd0s1` and can be overridden with `SUBHURD_BASEDEV`.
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

subhurd-diff demo           # snapshot of changes (optional)
subhurd-del demo            # stop and remove the subhurd and its delta
```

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
`127.0.0.1:3333`. See [Ephemeral gateway](#ephemeral-gateway).

## Configuration environment variables

| Variable | Default | Used by |
|----------|---------|---------|
| `SUBHURD_BASE` | `/var/lib/subhurds` | all management scripts (`subhurd-add`, `subhurd-boot`, `subhurd-del`, `subhurd-diff`, `subhurd-list`, `subhurd-net-setup`) |
| `SUBHURD_BASEDEV` | `dev:hd0s1` (`subhurd-boot`), `/dev/hd0s1` (`subhurd-diff`) | `subhurd-boot`, `subhurd-diff` |
| `SUBHURD_MAXSLOTS` | `63` | `subhurd-add`, `subhurd-gate` |
| `SUBHURD_SSH_TIMEOUT` | `120` | `subhurd-add` (seconds to wait for sshd) |
| `SUBHURD_TERM_GRACE` | `10` | `subhurd-del` (seconds before SIGKILL) |
| `SUBHURD_BOOT_TIMEOUT` | `60` | `subhurd-gate` (seconds to wait for sshd) |
| `SUBHURD_PARKED_MEM_MB` | `256` | `subhurd-gate` (MiB budget per parked subhurd) |
| `SUBHURD_BOOT` | `/var/lib/subhurds/bin/subhurd-boot` | `subhurd-gate -b` |
| `SUBHURD_TCPSPLICE` | `/var/lib/subhurds/bin/tcpsplice` | `subhurd-gate -S` |
| `SUBHURD_MASK_FILE` | unset | extra first-boot masks (`subhurd-boot`, `subhurd-gate -m`); see [Masking](#masking-identity-and-extra-files) |

The gatekeeper also accepts CLI flags `-d BASEDIR`, `-b BOOT`, `-S TCPSPLICE`
which override these variables for nonstandard installations.

## How it works

- **Delta-backed root:** `subhurd-boot` starts `boot` with a delta root store
  (a shared base store plus a per-subhurd delta file under
  `$SUBHURD_BASE/<name>/root.delta`). Clean blocks are read from the shared
  base; modified blocks are written to the subhurd's sparse delta file.
- **Persistent subhurds:** `subhurd-add` claims a slot, records configuration
  under `$SUBHURD_BASE/<name>/`, starts a host-local forwarder, boots the
  subhurd, and waits for sshd.
- **Ephemeral access:** `subhurd-gate` accepts SSH connections and serves each
  one with a freshly prepared subhurd, using per-subhurd directory and slot
  state rather than a central registry.
- **Change inspection:** `subhurd-diff` materializes a merged view from the
  base device and a subhurd's delta to produce a snapshot of modified/added
  files and deleted paths.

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
      PMgmt["subhurd-add / subhurd-list / subhurd-del"]

      subgraph P1["Subhurd 'demo'"]
        P1State[("/var/lib/subhurds/demo/\nconfig, pids")]
        P1Delta[("demo root.delta")]
        P1Fwd["tcpsplice -l\n127.0.0.1:&lt;port A&gt;"]
        P1Svc["Booted subhurd\n(services, e.g. sshd)"]
      end

      subgraph P2["Subhurd 'build'"]
        P2State[("/var/lib/subhurds/build/\nconfig, pids")]
        P2Delta[("build root.delta")]
        P2Fwd["tcpsplice -l\n127.0.0.1:&lt;port B&gt;"]
        P2Svc["Booted subhurd\n(services, e.g. sshd)"]
      end

      PMgmt -. manages .-> P1State
      PMgmt -. manages .-> P2State
      P1State --- P1Delta
      P2State --- P2Delta
      P1Fwd --> P1Svc
      P2Fwd --> P2Svc
    end

    subgraph Ephemeral["Ephemeral gateway (per-connection sessions)"]
      Gate["subhurd-gate\nlisten &lt;addr&gt;:&lt;port&gt;"]

      subgraph E1["Session 1"]
        E1Delta[("session root.delta")]
        E1Bridge["tcpsplice (stdio bridge)"]
        E1Svc["Ephemeral subhurd\n(services, e.g. sshd)"]
      end

      subgraph E2["Session 2"]
        E2Delta[("session root.delta")]
        E2Bridge["tcpsplice (stdio bridge)"]
        E2Svc["Ephemeral subhurd\n(services, e.g. sshd)"]
      end

      Gate -. "claim/boot + bridge" .-> E1Bridge
      Gate -. "claim/boot + bridge" .-> E2Bridge
      E1Bridge --> E1Svc
      E2Bridge --> E2Svc
    end

    Base[(Shared read-only base store/device)]

    subgraph Inspect["Change inspection (snapshot)"]
      Diff["subhurd-diff"]
      Out[("Modified/added files\n+ .deleted")]
      Diff --> Out
    end
  end

  C1 -->|"ssh -p &lt;port A&gt; localhost"| P1Fwd
  C2 -->|"ssh -p &lt;port B&gt; localhost"| P2Fwd
  C3 -->|"ssh -p &lt;port&gt; &lt;addr&gt;"| Gate
  C4 -->|"ssh -p &lt;port&gt; &lt;addr&gt;"| Gate

  Base -->|clean blocks| P1Svc
  P1Delta -->|dirty blocks/writes| P1Svc
  Base -->|clean blocks| P2Svc
  P2Delta -->|dirty blocks/writes| P2Svc
  Base -->|clean blocks| E1Svc
  E1Delta -->|dirty blocks/writes| E1Svc
  Base -->|clean blocks| E2Svc
  E2Delta -->|dirty blocks/writes| E2Svc

  Base -.-> Diff
  P1Delta -. "selected subhurd" .-> Diff
```

## Repository layout

- `delta/delta.c` - libstore delta class. Reads come from a read-only base
  unless a block is marked dirty in the per-subhurd bitmap; writes go to a
  sparse delta file. Store spec: `delta:base=<store-spec>:file=<path>[:ro]`.
- `subhurd-init.c` - PID 1 wrapper for subhurds. On the first boot of a delta
  it applies identity/mask setup, then execs `/hurd/init`; later boots of the
  same delta reuse its state.
- `subhurd-gate.c` - ephemeral SSH gatekeeper that serves each incoming SSH
  connection with a fresh subhurd (default listen address `127.0.0.1:3333`).
- `tcpsplice.c` - TCP splice helper for persistent forwarding (listen mode) and
  gatekeeper connections (stdio mode).
- `subhurd-add`, `subhurd-del`, `subhurd-list`, `subhurd-boot`,
  `subhurd-diff`, `subhurd-net-setup` - management and runtime scripts.
- `subhurd.boot` - boot script used by `boot` (runs `ext2fs` with
  `/hurd/subhurd-init` as the boot init program).
- `tests/` - `test-delta.c` (delta store unit test, intended for the target
  environment) and `test-init.c` (host-side check for `subhurd-init` behavior).
- `patches/0001-libstore-delta-store.patch` - in-tree libstore registration
  patch for later integration; the delta store is currently built out of tree.

## Prerequisites

### Build

- An `x86_64-gnu` cross toolchain (default: `$(HOME)/opt/x86_64-gnu`)
- A local Hurd source tree for headers and libstore sources (default:
  `$HURDKIT_DIR/3p/hurd`, read-only)
- Host tools: `make`, `cc`, `sh`, `file`; for packaging: `dpkg-deb` and
  `dpkg --print-architecture`

Override defaults with `make PREFIX=/path HURDKIT_DIR=/path (or HURD=/path)`.

### Runtime (target Hurd system)

- Root access for installation and for booting/managing subhurds
- Hurd boot/runtime tools used by the scripts (`boot`, `settrans`, networking
  translator/multiplexer support)
- Common utilities such as `bash`/`sh`, `coreutils` (including `md5sum`),
  `awk`, `sed`, `ps`, and networking tools
- `subhurd-diff` also uses `debugfs`, `dd`, `od`, `diff`, and `mktemp`

## Build and packaging

```sh
make            # cross-build tools/tests and syntax-check scripts
make check      # host-side checks (tests/test-init, sh -n, ELF listing)
```

`make` and `make check` do not boot or run subhurds. Built binaries target the
Hurd environment, not the build host.

```sh
make deb        # build build/subhurd-tools_<version>_<arch>.deb
```

Build on the target system when possible so the package architecture matches.
When cross-packaging, set `DEB_ARCH` to the value reported by the target
system's `dpkg --print-architecture`.

## Install and configuration

### Install

Install on the top-level Hurd system, or stage into a directory:

```sh
make install DESTDIR=/              # install on the target system
make install DESTDIR=/path/to/root  # stage files
```

`make install` installs the already built files from this tree (run `make`
first). `subhurd.boot` uses stock libdiskfs startup options available on this
tree (`--boot-init-program`, `--boot-command-line`) with
`/hurd/ext2fs.static`.

Installed commands are placed in `$SUBHURD_BASE/bin/` and are not added to
`PATH` automatically.

### Runtime state and paths

Subhurd state is stored under `$SUBHURD_BASE` as directories and files (no
central registry):

- `bin/` - installed tools and scripts
- `.slots/` - slot claim markers used to allocate subhurd slots
- `subhurd.boot` - boot script used by `boot`
- `<name>/` - per-subhurd state (for example `config`, `pids/`, and
  `root.delta`; additional output such as `modified/` may appear here)
- `net-fallback.sh` - fallback script written by `subhurd-net-setup` (after it
  is run)

`/hurd/subhurd-init` is installed as the subhurd PID 1 wrapper.

### Base root device

Before starting subhurds, verify the base root device configuration:

- `subhurd-boot` uses `dev:hd0s1` as the base store by default. Override with
  `SUBHURD_BASEDEV` if your system uses a different root device; `SUBHURD_BASE`
  overrides the `/var/lib/subhurds` state directory used by all the scripts.
- `subhurd-diff` defaults to `/dev/hd0s1` as the base device. Override with
  `SUBHURD_BASEDEV` (and override the subhurds directory with `SUBHURD_BASE` if
  needed).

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
  a PID-based state (`running` or `stale`), not a full health check. A
  `stale` entry’s slot (`.slots/<n>`) is reclaimed automatically by the
  next `subhurd-add` that needs a free slot; restart a stale subhurd
  with `subhurd-add NAME` (no recreation), or remove it with
  `subhurd-del NAME`.
- **`subhurd-del`:** stops subhurd-related processes, removes the subhurd's
  directory (including its delta and recorded state), and releases its slot.
  This discards the subhurd's changes.

### Ephemeral gateway

`subhurd-gate` accepts SSH connections and serves each one with a fresh
ephemeral subhurd (torn down when the session ends or the idle timeout is
reached). Run it on the target Hurd system as root, in the foreground.

By default it listens on `127.0.0.1:3333` and keeps a warm pool of parked
subhurds ready to reduce connection latency.

```sh
# Default listen address and port
subhurd-gate

# Listen on a specific address and port
subhurd-gate -a 192.168.2.100 -p 9000
```

To connect through the gateway, SSH to its listen address and port:

```sh
ssh -p 9000 <user>@192.168.2.100
```

Common options:

- `-a ADDR` - listen address (default `127.0.0.1`)
- `-p PORT` - listen port (default `3333`)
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

The gateway defaults to localhost; expose it on another address/port only when
you intend to accept connections there.

### Masking identity and extra files

On a fresh delta's first boot, `subhurd-init` replaces the top level's
identity files in the subhurd's overlay (hostname, machine-id, network
config, locked passwords, fresh SSH host keys). Later boots of the same
delta skip this, so persistent subhurds keep their identity.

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
because `subhurd-init` reads it *inside* the subhurd, through the delta
overlay. Masks apply on first boot only. Missing, non-absolute, or
refused paths (boot-critical files such as `/etc/init.d/urandom`,
`/etc/subhurd-id`, and anything under `/proc`, `/sys`, `/dev`) are
logged and skipped — a bad entry never blocks boot.

### Inspecting changes

```sh
subhurd-diff NAME [OUTDIR]
```

- Produces a snapshot of files changed in the subhurd's delta relative to the
  base device (default output: `$SUBHURD_BASE/<name>/modified`).
- Records deleted paths in `<OUTDIR>/.deleted`.
- Uses `/dev/hd0s1` as the base device by default. Override with
  `SUBHURD_BASEDEV`; override the subhurds directory with `SUBHURD_BASE`.
- Requires `debugfs` to be able to walk the base filesystem. Extraction can
  fail depending on the base filesystem or journal state.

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

- **`boot: delta: Invalid argument to --store-type`:** the delta store class
  is not registered in this system's `boot`. Apply
  `patches/0001-libstore-delta-store.patch` to the Hurd source tree and rebuild
  `boot`/`ext2fs.static` before running `subhurd-boot`.
- **`subhurd-add` times out waiting for SSH:** verify the base device in
  `subhurd-boot`, networking/mux/pfinet setup, and that the subhurd can boot
  and provide an SSH service. Check the subhurd's state under
  `$SUBHURD_BASE/<name>/` and clean up with `subhurd-del NAME` if needed.
- **`subhurd-list` shows `stale`:** recorded processes are no longer running.
  Inspect the subhurd's directory if you need to preserve data, then remove it
  with `subhurd-del NAME`.
- **"No free slots" / cannot create subhurds:** remove unused subhurds, check
  for stale entries, and ensure the system has sufficient runtime resources for
  additional subhurds. The gatekeeper may also reject connections when at
  capacity. The slot pool defaults to 63; override with `SUBHURD_MAXSLOTS`
  (must be set consistently for `subhurd-add` and `subhurd-gate`, and within
  the gate's compile-time ceiling of 255).
- **`subhurd-diff` fails or produces incomplete results:** confirm the correct
  base device (`SUBHURD_BASEDEV`), ensure `debugfs` is available, and note that
  extraction may fail if `debugfs` cannot walk the base filesystem in its
  current state.
- **Gateway unreachable:** confirm `subhurd-gate` is running, check the listen
  address/port (`-a`/`-p`), client reachability to that address, and that
  subhurd networking and required runtime resources are available.
- **Network issues after setup:** `subhurd-net-setup` writes
  `$SUBHURD_BASE/net-fallback.sh` and does not re-point `pfinet`
  automatically. Review the fallback script and the manual `pfinet` steps
  carefully before making live translator changes.

## Status and limitations

### Implemented

- Delta store implementation and on-disk format handling (`delta/delta.c`)
- Subhurd init wrapper, boot script, gatekeeper, TCP splice helper, and
  management scripts
- Installation layout, Debian packaging target, and out-of-tree libstore build
  wiring

### Host-checked

- `make check` runs `tests/test-init`, shell syntax checks, and verifies built
  artifacts
- Host-side checks exercised so far include `subhurd-init` md5sum plumbing,
  `tcpsplice` listen/stdio and refused-target behavior, gatekeeper refusal and
  boot-failure teardown paths, and `subhurd-diff` behavior on ext2 images

### Requires validation on a target Hurd system

- Running `tests/test-delta` in the target environment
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
- `subhurd-diff` is a snapshot workflow and may fail when `debugfs` cannot walk
  the base filesystem in its current state.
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
- Confirmed on a Debian/Hurd VM: `subhurd-net-setup` installs `/dev/eth0m`
  successfully, but `subhurd-boot` then fails with
  `delta: Invalid argument to --store-type` because the delta store class is
  not registered in the VM's `boot` binary. Applying
  `patches/0001-libstore-delta-store.patch` to Hurd source and rebuilding
  `boot` is required before `subhurd-add` can complete.
