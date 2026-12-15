# ProstaReader

**QNX 8.0 firmware bench for a point-of-care electrochemical PSA triage reader**

> **Disclaimer:** ProstaReader is an open-source software prototype using simulated electrochemical traces. The strip simulator, calibration constants, and example risk bands are for systems-engineering evaluation only and are **not** validated for clinical use or patient diagnosis.

---

## Why this project exists

Prostate cancer is one of the most common male cancers worldwide—accounting for roughly 1.5 million new diagnoses and nearly 400,000 deaths every year—and across underserved, rural, and primary-care settings globally, far too many men are still caught late. Central hospital laboratory PSA analyzers (ELISA/CLIA) require lab infrastructure, travel, and multi-day turnaround. Rapid lateral-flow PSA cassettes used in clinics and community pharmacies are easier to deploy, but they only show a rough yes/no line around 4 ng/mL, provide no free-to-total PSA ratio to help separate benign enlargement from higher-risk cases, and offer weak protection against faulty runs.

If you want to put a quantitative, glucometer-style electrochemical reader into primary-care clinics and pharmacies worldwide, drawing a curve on a screen is the easy part. The hard software problem is **making sure an operator never acts on a bad reading**:

1. **Back-to-back runs in a busy pharmacy:** A pharmacist runs one valid finger-prick strip, then runs a second strip that does not draw enough blood, has a fouled control channel, or suffers reference drift. Old numbers must disappear immediately when a new run starts, and a rejected strip must tell the operator *what failed* instead of showing a questionable PSA figure.
2. **Electrochemical step timing:** Differential pulse voltammetry (DPV) steps potential across an electrode and samples current as capacitive background charge decays ($i_c(t) \propto e^{-t/RC}$). If operating-system scheduling jitter shifts when steps are sampled, background current leaks into the peak measurement and skews the calculated concentration.
3. **UI crashes during an active scan:** A dashboard or network hiccup should never interrupt a 100-step hardware scan or wedge the device driver.

ProstaReader implements that reader architecture natively in C on **QNX SDP 8.0**. There is no cloud dependency, machine-learning model, or patient database.

---

## Process architecture on QNX 8.0

Instead of putting sensor timing, strip checks, and HTTP rendering inside one monolithic loop, ProstaReader splits the work across isolated QNX user-space processes:

| Process / Location | Source | What it does |
| :--- | :--- | :--- |
| `pstat` (`/dev/pstat`) on QNX guest | `src/pstat.c`, `include/pstat.h` | POSIX QNX Resource Manager (`resmgr_attach`). Runs a Priority-50 `SCHED_FIFO` acquisition thread woken every 10 ms by kernel timer pulses (`SIGEV_PULSE_INIT` / `MsgReceivePulse`). Measures step spacing with `ClockCycles()`, evaluates five quality-control gates, and **zeroes peak currents inside the driver** if any strip or timing check fails. |
| `reader` on QNX guest | `src/reader.c`, `src/triage.c`, `src/dashboard.h` | Runs at normal priority (`10r`). Talks to `/dev/pstat` via typed `devctl()` calls (`DCMD_PSTAT_START`, `DCMD_PSTAT_RESULT`), matches each completed scan by `accepted_id` and driver PID, applies Langmuir calibration and age-adjusted triage bands, and serves the local bench UI on port `8080`. |
| `guardian` on QNX guest | `src/guardian.c` | Minimal supervisor that spawns `pstat` and `reader` and restarts an exited child with `posix_spawn()`, measuring monotonic recovery time. (Production hardware would use QNX `ham`.) |
| `cpuload` on QNX guest | `src/cpuload.c` | Optional lower-priority worker used to verify that background CPU load does not disturb the Priority-50 pulse loop. |
| Host build & smoke client | `Makefile`, `tests/` | Cross-compiles the four QNX binaries with `qcc`, runs host unit tests on `triage.c`, and exercises six consecutive scans over a loopback port forward. |

### Driver-enforced quality control (`/dev/pstat`)

Before `pstat` marks a 100-step scan `DONE`, `finish_scan()` checks:
* **Sample wetting:** fill-detect impedance must be $\le 50\text{ k}\Omega$ (`STRIP_NOT_FILLED`).
* **Step determinism:** worst `ClockCycles()` pulse jitter must stay within the active deadline (`2000 us` default, or `25 us` in strict deadline-test mode -> `TIMING_VIOLATION`).
* **Working electrode integrity:** baseline residual RMS noise must be $\le 0.080\text{ uA}$ (`ELECTRODE_DEFECT`).
* **Reference stability:** baseline slope drift across the sweep must be $\le 0.250\text{ uA}$ (`BASELINE_DRIFT`).
* **Control-channel specificity:** unfunctionalized control electrode peak must stay $\le 0.100\text{ uA}$ (`CONTROL_ELECTRODE_SIGNAL`).

When any check fails, `/dev/pstat` keeps the raw 3-channel curves so the operator can see *why* the strip was rejected, but overwrites `peak_ua` with zeros before any client can read the result.

### Evidence of QNX 8.0 use (reviewer index)

* **QNX version, target & toolchain:** Built with **QNX SDP 8.0** using **`qcc -Vgcc_ntox86_64`** (`Makefile`, lines 7–8; also supports `ARCH=aarch64le`), linking `-lsocket` for `io-sock` networking, and verified on **QNX OS 8.0.0 `x86_64` inside QEMU/KVM** (`mkqnximage --type=qemu --arch=x86_64`).
* **Native QNX headers & microkernel APIs:**
  * `src/pstat.c`: `<sys/neutrino.h>`, `<sys/iofunc.h>`, `<sys/dispatch.h>`, `<sys/syspage.h>` — mounts `/dev/pstat` via `dispatch_create()`, `iofunc_func_init()`, `iofunc_attr_init()`, `resmgr_attach()`, `dispatch_block()`, and `dispatch_handler()`; drives 10 ms DPV steps on a Priority-50 `SCHED_FIFO` thread via `ChannelCreate(_NTO_CHF_PRIVATE)`, `ConnectAttach()`, `SIGEV_PULSE_INIT()`, and `MsgReceivePulse()`; measures hardware step jitter with `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec`; protects shared state with QNX's default priority-inheriting `pthread_mutex_t`.
  * `include/pstat.h` & `src/reader.c`: `<devctl.h>` — defines typed `__DIOTF` (`DCMD_PSTAT_START`) and `__DIOF` (`DCMD_PSTAT_RESULT`) contracts invoked via `devctl()`, with automatic `/dev/pstat` reconnection if the driver restarts.
  * `src/guardian.c`: `<spawn.h>` — supervises `pstat` and `reader` via `posix_spawn()` and measures `CLOCK_MONOTONIC` respawn latency (~2–4 ms) when `reader` terminates mid-scan.
* **Target verification commands:** `uname -a`, `pidin | grep -E "prio|guardian|pstat|reader"` (confirming `50f RECEIVE` on `pstat` thread 2 vs `10r` on `reader`), `cat /dev/pstat`, and `python3 tests/scan_smoke.py`.

---

## Building and running on QNX SDP 8.0

### Prerequisites
* Linux or WSL2 Ubuntu 24.04 host with `build-essential`, `python3`, `openssh-client`, and `qemu-system-x86_64`.
* Licensed **Linux-host QNX SDP 8.0** installation (`qcc` and `mkqnximage`). Keep your SDK, license, and VM images outside this repository.

### 1. Run host unit tests and cross-compile for QNX 8.0 (`x86_64`)

```bash
make test
source ~/qnx800/qnxsdp-env.sh
command -v qcc mkqnximage qemu-system-x86_64
make ARCH=x86_64
file build/x86_64/{pstat,reader,guardian,cpuload}
```

*(For Raspberry Pi 4/5 or ARM64 QEMU targets, build with `make ARCH=aarch64le`.)*

### 2. Build and boot an isolated QNX 8.0 QEMU guest

From a separate working directory outside this repository (for example `~/qnx-vm`):

```bash
test -f ~/.ssh/id_ed25519 || ssh-keygen -q -t ed25519 -N "" -f ~/.ssh/id_ed25519
mkdir -p ~/qnx-vm && cd ~/qnx-vm
source ~/qnx800/qnxsdp-env.sh
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --noprompt
```

Boot the generated image using `mkqnximage --run` (if bridge networking is configured on your Linux host) or with QEMU user-mode loopback forwarding (works out-of-the-box on WSL2 without root bridge setup):

```bash
qemu-system-x86_64 -smp 2 --enable-kvm --cpu host -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:18080-:8080 \
  -device virtio-net-pci,netdev=net0 \
  -display none -kernel output/ifs.bin -serial file:output/qemu.out \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -daemonize
```

### 3. Copy the binaries to QNX and start the services

From the project root on the host:

```bash
ssh -p 2222 root@127.0.0.1 'mkdir -p /tmp/prostareader'
scp -O -P 2222 build/x86_64/{pstat,reader,guardian,cpuload} root@127.0.0.1:/tmp/prostareader/
ssh -p 2222 root@127.0.0.1
```

*(Note: `-O` selects legacy SCP transfer on OpenSSH 9+ clients talking to minimal QNX `sshd` images.)*

Inside the QNX shell:

```sh
uname -a
cd /tmp/prostareader && ./guardian ./pstat ./reader
```

* Open **`http://127.0.0.1:18080/`** in your host browser to exercise valid scans, strip faults, RTOS jitter limits, and mid-scan `SIGABRT` UI crash recovery.
* In a second QNX shell, run `cat /dev/pstat` and `pidin | grep -E "prio|guardian|pstat|reader"` to inspect the driver state and thread priorities directly.

### 4. Run the automated smoke test

From the host project root (while no manual browser scan is in flight):

```bash
python3 tests/scan_smoke.py
```

`scan_smoke.py` runs six back-to-back scans over `127.0.0.1:18080` (one valid strip, four distinct strip faults, and one valid recovery strip) and exits non-zero if any scan ID is skipped, any raw curve is incomplete, or any rejected strip leaks a concentration result.

---

## Companion QNX 8.0 Codelab

See [TUTORIAL.md](TUTORIAL.md) for a step-by-step walkthrough of how `/dev/pstat` wires `resmgr_attach()`, typed `__DIOTF` `devctl()` contracts, priority-inheriting mutexes, `SIGEV_PULSE_INIT` monotonic timer pulses, and `ClockCycles()` jitter verification on QNX 8.0.

## License

Released under the [MIT License](LICENSE).
