# Codelab: Building a Safety-Gated QNX 8.0 Resource Manager with Timer Pulses & Fault-Isolated UI Recovery

> **Target Platform:** QNX Software Development Platform (SDP) 8.0 (`qcc -Vgcc_ntox86_64` or `gcc_ntoaarch64le`)  
> **Target Runtime:** QNX OS 8.0 on QEMU (`x86_64`) or Raspberry Pi 4/5 (`aarch64le`)  
> **Time to Complete:** ~25 minutes  
> **Safety Disclaimer:** *ProstaReader uses simulated electrochemical traces for software architecture demonstration. It is not a medical device.*

---

## 1. What You Will Learn

In precision medical and electrochemical instruments, such as **Differential Pulse Voltammetry (DPV)** point-of-care readers, two failure modes routinely corrupt embedded prototypes on general-purpose operating systems:

1. **Unbounded Sampling Jitter:** During each potential step, non-faradaic capacitive charging current decays exponentially ($i_c(t) \propto e^{-t/RC}$) while the faradaic analyte signal decays more slowly ($t^{-1/2}$). Sampling a step a few milliseconds late or early changes residual background current and produces a false clinical reading.
2. **Monolithic Fault Coupling & Stale Values:** When sensor acquisition, quality control (QC), and network/UI rendering share one process, or when a bad strip is rejected only in the UI, a UI crash interrupts hardware sampling, or a failed scan leaves the previous patient's number visible on screen.

In this codelab, you will build and verify a **three-process QNX 8.0 architecture** that solves both problems natively in C:

* **`pstat` (`/dev/pstat`)**: A POSIX **QNX Resource Manager** (`resmgr_attach`, `iofunc_*`) paired with a **Priority-50 `SCHED_FIFO` acquisition thread** woken every `10,000 µs` by kernel **Timer Pulses** (`SIGEV_PULSE_INIT` / `MsgReceivePulse`), verifying step-to-step determinism via **`ClockCycles()`** and zeroing peak currents *inside the driver* whenever any strip or timing QC check fails.
* **`reader`**: An isolated normal-priority (`10r`) triage and HTTP dashboard client communicating exclusively over typed **`devctl()`** commands (`__DIOTF` / `__DIOF`) with request-ID freshness matching.
* **`guardian`**: A lightweight process supervisor demonstrating millisecond `posix_spawn()` self-healing when `reader` crashes mid-scan, while `/dev/pstat` completes the 100-step hardware pulse sweep uninterrupted.

```
 +-------------------------------------------------------------------------+
 |                         QNX 8.0 Microkernel (procnto)                   |
 +-----------------------------------+-------------------------------------+
                 ^                   | Timer Pulse (10 ms, Prio 50)
                 |                   v
    +------------+-------------------------+        devctl(START / RESULT)
    |  pstat (/dev/pstat Resource Manager) | <----------------------------+
    |  - Dispatch thread (10r): io_read,   |                              |
    |    io_devctl + priority-inherit lock |        +---------------------+---+
    |  - Acq thread (50f SCHED_FIFO):      |        |  reader (HTTP :8080)    |
    |    MsgReceivePulse + ClockCycles()   |        |  - Normal prio (10r)    |
    |  - 5-Gate Driver QC zeroes peaks     |        |  - Crash-isolated from  |
    |    before release on any fault       |        |    acquisition loop     |
    +--------------------------------------+        +-------------------------+
```

---

## 2. Step 1: Define a Typed `devctl()` Contract (`include/pstat.h`)

QNX clients talk to user-space resource managers through standard POSIX descriptors (`open`, `read`, `devctl`), which QNX's C library translates into synchronous `MsgSend()` IPC.

Use `__DIOTF` ("Data In/Out: To and From driver") on `DCMD_PSTAT_START` so the driver atomically assigns and returns `accepted_id`. That prevents a client from ever mistaking an older cached scan for its own request:

```c
#include <stdint.h>
#include <devctl.h>

#define PSTAT_PATH "/dev/pstat"

typedef struct {
    double   true_tpsa_ngml;
    double   true_fpsa_ngml;
    uint32_t fault;
    uint32_t accepted_id; /* OUT: assigned atomically by /dev/pstat */
} pstat_start_t;

#define DCMD_PSTAT_START  __DIOTF(_DCMD_MISC, 0x51, pstat_start_t)
#define DCMD_PSTAT_RESULT __DIOF(_DCMD_MISC,  0x52, pstat_result_t)
```

---

## 3. Step 2: Drive Deterministic Steps with QNX Timer Pulses & `ClockCycles()`

Instead of calling `usleep()` (which drifts and accumulates scheduling latency), create a private QNX channel (`ChannelCreate`) and configure a monotonic POSIX timer to deliver a non-blocking **Pulse** at priority `50`:

```c
int chid = ChannelCreate(_NTO_CHF_PRIVATE);
int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

struct sigevent ev;
SIGEV_PULSE_INIT(&ev, coid, 50 /* ACQ_PRIORITY */, PULSE_CODE_TICK, 0);

timer_t tid;
timer_create(CLOCK_MONOTONIC, &ev, &tid);
struct itimerspec its = {
    .it_value    = { 0, 10000000 }, /* 10 ms */
    .it_interval = { 0, 10000000 }
};
timer_settime(tid, 0, &its, NULL);
```

Inside the `SCHED_FIFO` thread loop, measure the exact hardware timestamp of each wakeup using `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec`:

```c
const double cps = (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;

for (;;) {
    struct _pulse p;
    if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) continue;
    uint64_t now = ClockCycles();

    if (k > 0) {
        double dt_us = (now - last) * 1e6 / cps;
        double jit   = fabs(dt_us - 10000.0);
        if (jit > work.jitter_max_us) work.jitter_max_us = jit;
    }
    last = now;
    /* Sample channels and advance step k... */
}
```

### Enforce Safety Inside the Driver

Before publishing `ST_DONE`, `finish_scan()` checks sample fill impedance, timing jitter (`QC_TIMING_VIOLATION`), electrode RMS noise, baseline drift, and control-electrode specificity. If **any** check fails, the driver zeroes `peak_ua` before releasing the struct:

```c
if (qc != QC_PASS) {
    /* Raw curves remain available for troubleshooting,
     * but calibrated peak currents are wiped inside the driver. */
    memset(r->peak_ua, 0, sizeof r->peak_ua);
    memset(r->peak_e_mv, 0, sizeof r->peak_e_mv);
}
```

---

## 4. Step 3: Mount `/dev/pstat` with `resmgr_attach()`

By implementing `io_read` alongside `io_devctl`, any operator or script on QNX can inspect driver health directly from a shell with `cat /dev/pstat`, completely independent of the HTTP/UI process:

```c
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
iofuncs.read   = io_read;
iofuncs.devctl = io_devctl;
iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

resmgr_attach(dpp, &rattr, "/dev/pstat", _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr);
```

Note that `g_lock` (`PTHREAD_MUTEX_INITIALIZER`) uses **QNX priority inheritance** by default: if the priority-10 `io_devctl` thread holds `g_lock` when the priority-50 `acq_thread` contends for it, the microkernel temporarily boosts the holder to priority 50 so a medium-priority task (like background CPU load) cannot cause unbounded priority inversion.

---

## 5. Step 4: Build, Boot on QNX 8.0, and Verify

### 1. Cross-compile with `qcc`
```bash
source ~/qnx800/qnxsdp-env.sh
make test
make ARCH=x86_64
file build/x86_64/{pstat,reader,guardian,cpuload}
```

### 2. Deploy to QNX 8.0 (`x86_64` QEMU guest) and start processes
```bash
scp -O -P 2222 build/x86_64/{pstat,reader,guardian,cpuload} root@127.0.0.1:/tmp/prostareader/
ssh -p 2222 root@127.0.0.1
```

Inside QNX:
```sh
uname -a
cd /tmp/prostareader && ./guardian ./pstat ./reader
```

### 3. Verify real-time thread scheduling with `pidin`
In a second QNX shell:
```sh
pidin | grep -E "prio|guardian|pstat|reader"
```
You will see `pstat` thread `2` running at **`50f` (Priority 50 `SCHED_FIFO`)** blocked on `RECEIVE` waiting for kernel timer pulses, while `reader` runs in a separate address space at **`10r` (Priority 10 Round-Robin)**.

### 4. Inspect `/dev/pstat` and run the automated smoke test
From the host:
```bash
python3 tests/scan_smoke.py
```
And inside QNX:
```sh
cat /dev/pstat
```
Output:
```text
pstat: pid=737304 sched=50f(SCHED_FIFO) scan=#6 state=DONE(100/100) qc=PASS
  peak tPSA=0.785 uA  fPSA=0.317 uA  control=0.047 uA (raw ctrl=0.047 uA)
  fill=3.5 kOhm  noise=0.015 uA  drift=0.029 uA
  step period: mean=9994.3 us  min=9104.0 us  max=10965.0 us  max jitter=965.0 / 2000.0 us
```

### 5. Prove Mid-Scan Fault Isolation
Open `http://127.0.0.1:18080/` and click **`⚡ 7. Crash UI Mid-Scan (Self-Heal)`**:
1. `/dev/pstat` begins a 1.0-second, 100-step pulse scan.
2. At ~280 ms into the scan, `reader` receives `SIGABRT` and terminates.
3. `guardian` respawns a new `reader` process (`new PID`) in **~1–2 ms**.
4. `/dev/pstat` (`same PID`) never drops a pulse, finishes step `100/100`, and the respawned UI immediately renders the completed voltammogram.
