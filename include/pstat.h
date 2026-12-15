/*
 * pstat.h - shared interface between the /dev/pstat resource manager
 *           (simulated multi-channel potentiostat) and its clients.
 *
 * ProstaReader: QNX 8.0 reader firmware for a point-of-care,
 * glucometer-style electrochemical PSA triage test.
 * RESEARCH PROTOTYPE - simulated strip, NOT a medical device.
 */
#ifndef PSTAT_H
#define PSTAT_H

#include <stdint.h>
#include <devctl.h>

#define PSTAT_PATH        "/dev/pstat"

/* ---- Scan geometry: differential pulse voltammetry (DPV) ---- */
#define PSTAT_NCH         3        /* 0 = total PSA, 1 = free PSA, 2 = control (no aptamer) */
#define PSTAT_NSTEPS      100      /* potential steps per scan                      */
#define PSTAT_E_START_MV  (-500)   /* scan start, mV vs Ag/AgCl                     */
#define PSTAT_E_STEP_MV   5        /* step height, mV                               */
#define PSTAT_STEP_NS     10000000 /* 10 ms per step -> 1.0 s total scan            */

#define CH_TPSA    0
#define CH_FPSA    1
#define CH_CONTROL 2

/* ---- Strip-lot calibration (Langmuir isotherm, per channel) ----
 * peak_uA = IMAX * C / (KD + C). Above 93% of IMAX (~132.9 ng/mL tPSA),
 * the isotherm flattens and is reported as above simulated measuring range. */
#define CAL_IMAX_UA_TPSA  2.00
#define CAL_KD_NGML_TPSA  10.0
#define CAL_IMAX_UA_FPSA  1.20
#define CAL_KD_NGML_FPSA  2.50
#define CAL_PEAK_E0_MV    (-250)   /* methylene-blue-like redox label */
#define CAL_MAX_TPSA_NGML 132.8    /* 0.93 / 0.07 * 10.0 ng/mL        */

/* ---- Fault injection (demo) ---- */
enum pstat_fault {
    FAULT_NONE = 0,
    FAULT_UNFILLED,        /* not enough blood on the strip           */
    FAULT_CONTAMINATED,    /* nonspecific binding on control electrode */
    FAULT_DRIFT,           /* reference electrode drifting             */
    FAULT_BROKEN_WE,       /* cracked / open working electrode         */
    FAULT_TIGHT_JITTER,    /* enforce 50 us jitter budget -> RTOS gate */
    FAULT_NFAULTS
};

/* ---- Quality-control verdicts (decided inside the driver, before release) ---- */
enum pstat_qc {
    QC_PASS = 0,
    QC_NOT_FILLED,
    QC_NONSPECIFIC,
    QC_DRIFT,
    QC_ELECTRODE_DEFECT,
    QC_WRONG_PEAK,
    QC_TIMING_VIOLATION
};

enum pstat_state { ST_IDLE = 0, ST_SCANNING, ST_DONE };

/* START: describes the (simulated) sample placed on the strip.
 * Uses __DIOTF so the driver atomically returns accepted_id for freshness matching. */
typedef struct {
    double   true_tpsa_ngml;   /* simulator ground truth */
    double   true_fpsa_ngml;
    uint32_t fault;            /* enum pstat_fault       */
    uint32_t accepted_id;      /* OUT: scan_id assigned by /dev/pstat */
} pstat_start_t;

typedef struct {
    uint32_t state;                  /* enum pstat_state                  */
    uint32_t qc;                     /* enum pstat_qc                     */
    uint32_t scan_id;                /* monotonic per driver instance     */
    uint32_t step_progress;          /* 0..PSTAT_NSTEPS during SCANNING   */
    int32_t  driver_pid;             /* PID of /dev/pstat resource mgr    */
    int32_t  acq_priority;           /* SCHED_FIFO priority (50)          */
    double   jitter_limit_us;        /* active hard jitter ceiling (us)   */
    double   peak_ua[PSTAT_NCH];     /* zeroed unless qc == QC_PASS       */
    double   peak_e_mv[PSTAT_NCH];   /* zeroed unless qc == QC_PASS       */
    /* diagnostic QC metrics (always populated so operator sees WHY it failed) */
    double   noise_ua;               /* residual RMS, total-PSA ch        */
    double   drift_ua;               /* baseline drift, total-PSA ch      */
    double   ctrl_ua;                /* raw control-channel peak (uA)     */
    double   fill_kohm;              /* fill-detect impedance (kOhm)      */
    /* deterministic-timing evidence measured via QNX ClockCycles() */
    double   step_min_us, step_max_us, step_mean_us, jitter_max_us;
    /* raw curves (always returned so the UI can plot WHY a strip failed) */
    float    curve_ua[PSTAT_NCH][PSTAT_NSTEPS];
} pstat_result_t;

#define DCMD_PSTAT_START  __DIOTF(_DCMD_MISC, 0x51, pstat_start_t)
#define DCMD_PSTAT_RESULT __DIOF(_DCMD_MISC,  0x52, pstat_result_t)

static inline const char *pstat_qc_str(uint32_t qc) {
    switch (qc) {
    case QC_PASS:             return "PASS";
    case QC_NOT_FILLED:       return "STRIP_NOT_FILLED";
    case QC_NONSPECIFIC:      return "CONTROL_ELECTRODE_SIGNAL";
    case QC_DRIFT:            return "BASELINE_DRIFT";
    case QC_ELECTRODE_DEFECT: return "ELECTRODE_DEFECT";
    case QC_WRONG_PEAK:       return "PEAK_OUT_OF_WINDOW";
    case QC_TIMING_VIOLATION: return "TIMING_VIOLATION";
    default:                  return "UNKNOWN";
    }
}

#endif /* PSTAT_H */
