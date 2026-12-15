/*
 * pstat.c - /dev/pstat : simulated 3-channel potentiostat resource manager.
 *
 *  - Acquisition thread: SCHED_FIFO priority 50, woken by a periodic
 *    timer PULSE every PSTAT_STEP_NS. Each pulse = one DPV potential step.
 *    Step-to-step timing is measured with ClockCycles() to prove determinism.
 *  - Quality control runs HERE, inside the driver, so no client (UI, app,
 *    network) can ever receive a concentration-bearing result from a bad strip.
 *  - Clients talk to it with POSIX open()/read()/devctl().
 *
 *  cat /dev/pstat            -> human-readable status + timing telemetry
 *  devctl(DCMD_PSTAT_START)  -> load a simulated sample and return accepted_id
 *  devctl(DCMD_PSTAT_RESULT) -> fetch result + raw curves + timing stats
 *
 * RESEARCH PROTOTYPE - simulated strip, NOT a medical device.
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include "pstat.h"

#define ACQ_PRIORITY         50
#define PULSE_CODE_TICK      (_PULSE_CODE_MINAVAIL + 1)

/* QC thresholds */
#define QC_FILL_MAX_KOHM     50.0   /* above this the strip is not wetted         */
#define QC_CONTROL_MAX_UA    0.10   /* control electrode must stay flat           */
#define QC_DRIFT_MAX_UA      0.25   /* baseline end-to-end change after slope fit */
#define QC_NOISE_MAX_UA      0.08   /* residual RMS                               */
#define QC_PEAK_WINDOW_MV    50
#define QC_JITTER_MAX_US     (PSTAT_STEP_NS / 1000.0 * 0.20) /* 2000 us (20%)     */
#define QC_TIGHT_JITTER_US   25.0   /* strict 25 us deadline for RTOS gate demo   */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* QNX priority-inheriting mutex */
static pstat_start_t   g_req;
static pstat_result_t  g_res;
static uint32_t        g_next_id;
static volatile int    g_start_pending;

static unsigned        g_seed = 12345;
static double          g_jitter_max_us = QC_JITTER_MAX_US; /* override with -j <us> */

/* ------------------------------------------------------------------ */
/*  Electrochemistry simulator                                        */
/* ------------------------------------------------------------------ */
static double gauss_noise(double sigma) {
    double u1 = (rand_r(&g_seed) + 1.0) / ((double)RAND_MAX + 2.0);
    double u2 = (rand_r(&g_seed) + 1.0) / ((double)RAND_MAX + 2.0);
    return sigma * sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

static double langmuir(double imax, double kd, double c) {
    return (c <= 0) ? 0.0 : imax * c / (kd + c);
}

/* Current on channel ch at step k for the current request. */
static double sim_current(int ch, int k, const pstat_start_t *rq) {
    double e_mv  = PSTAT_E_START_MV + k * PSTAT_E_STEP_MV;
    double base  = 0.30 + 0.0004 * (e_mv - PSTAT_E_START_MV);  /* capacitive baseline */
    double sigma = 0.015;
    double peak  = 0.0;

    if (ch == CH_TPSA)    peak = langmuir(CAL_IMAX_UA_TPSA, CAL_KD_NGML_TPSA, rq->true_tpsa_ngml);
    if (ch == CH_FPSA)    peak = langmuir(CAL_IMAX_UA_FPSA, CAL_KD_NGML_FPSA, rq->true_fpsa_ngml);
    if (ch == CH_CONTROL) peak = 0.0;

    switch (rq->fault) {
    case FAULT_UNFILLED:     base = 0.02; peak *= 0.05; sigma = 0.01; break;
    case FAULT_CONTAMINATED: if (ch == CH_CONTROL) peak = 0.45; break;
    case FAULT_DRIFT:        base += 0.008 * k; break;           /* ramps ~0.8 uA */
    case FAULT_BROKEN_WE:    if (ch == CH_TPSA) { peak *= 0.3; sigma = 0.20; } break;
    default: break;
    }
    double w = 50.0; /* mV */
    double g = exp(-0.5 * pow((e_mv - CAL_PEAK_E0_MV) / w, 2));
    return base + peak * g + gauss_noise(sigma);
}

static double sim_fill_kohm(const pstat_start_t *rq) {
    return (rq->fault == FAULT_UNFILLED) ? 900.0 + gauss_noise(50) : 4.0 + gauss_noise(0.5);
}

/* ------------------------------------------------------------------ */
/*  Signal processing + QC (runs in the acquisition thread)           */
/* ------------------------------------------------------------------ */
#define EDGE 15  /* points at each end used for baseline */

static void analyse_channel(const float *y, double *peak, double *peak_e, double *rms,
                            double *drift) {
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    for (int i = 0; i < EDGE; i++) { x1 += i; y1 += y[i]; }
    for (int i = PSTAT_NSTEPS - EDGE; i < PSTAT_NSTEPS; i++) { x2 += i; y2 += y[i]; }
    x1 /= EDGE; y1 /= EDGE; x2 /= EDGE; y2 /= EDGE;
    double slope = (y2 - y1) / (x2 - x1);

    double best = -1e9; int best_i = 0; double ss = 0; int n = 0;
    for (int i = 0; i < PSTAT_NSTEPS; i++) {
        double r = y[i] - (y1 + slope * (i - x1));
        if (r > best) { best = r; best_i = i; }
        if (i < EDGE || i >= PSTAT_NSTEPS - EDGE) { ss += r * r; n++; }
    }
    *peak   = best;
    *peak_e = PSTAT_E_START_MV + best_i * PSTAT_E_STEP_MV;
    *rms    = sqrt(ss / n);
    /* expected capacitive slope is 0.0004 uA/mV * 5 mV/step = 0.002 uA/step */
    *drift  = fabs(slope - 0.002) * PSTAT_NSTEPS;
}

static void finish_scan(pstat_result_t *r) {
    double rms[PSTAT_NCH], drift[PSTAT_NCH];
    for (int ch = 0; ch < PSTAT_NCH; ch++)
        analyse_channel(r->curve_ua[ch], &r->peak_ua[ch], &r->peak_e_mv[ch], &rms[ch], &drift[ch]);

    /* Preserve physical diagnostics so the UI/operator can see WHY QC failed */
    r->noise_ua = rms[CH_TPSA];
    r->drift_ua = drift[CH_TPSA];
    r->ctrl_ua  = r->peak_ua[CH_CONTROL];

    uint32_t qc = QC_PASS;
    if (r->fill_kohm > QC_FILL_MAX_KOHM)                    qc = QC_NOT_FILLED;
    else if (r->jitter_max_us > r->jitter_limit_us)         qc = QC_TIMING_VIOLATION;
    else if (rms[CH_TPSA] > QC_NOISE_MAX_UA ||
             rms[CH_FPSA] > QC_NOISE_MAX_UA)                qc = QC_ELECTRODE_DEFECT;
    else if (drift[CH_TPSA] > QC_DRIFT_MAX_UA)              qc = QC_DRIFT;
    else if (r->peak_ua[CH_CONTROL] > QC_CONTROL_MAX_UA)    qc = QC_NONSPECIFIC;
    else if (r->peak_ua[CH_TPSA] > 0.05 &&
             abs((int)r->peak_e_mv[CH_TPSA] - CAL_PEAK_E0_MV) > QC_PEAK_WINDOW_MV)
                                                            qc = QC_WRONG_PEAK;
    r->qc = qc;
    if (qc != QC_PASS) {             /* safety gate: never release peaks from a bad strip */
        memset(r->peak_ua, 0, sizeof r->peak_ua);
        memset(r->peak_e_mv, 0, sizeof r->peak_e_mv);
    }
    r->step_progress = PSTAT_NSTEPS;
    r->state = ST_DONE;
}

/* ------------------------------------------------------------------ */
/*  Acquisition thread: timer pulse -> one potential step             */
/* ------------------------------------------------------------------ */
static void *acq_thread(void *arg) {
    (void)arg;
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) { perror("pstat: channel"); exit(EXIT_FAILURE); }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, ACQ_PRIORITY, PULSE_CODE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) { perror("pstat: timer_create"); exit(EXIT_FAILURE); }
    struct itimerspec its = { .it_value = {0, PSTAT_STEP_NS}, .it_interval = {0, PSTAT_STEP_NS} };
    timer_settime(tid, 0, &its, NULL);

    const double cps = (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    const int32_t my_pid = (int32_t)getpid();
    pstat_start_t rq; memset(&rq, 0, sizeof rq);
    pstat_result_t work; memset(&work, 0, sizeof work);
    int k = -1;                       /* -1 = idle */
    uint64_t last = 0; double sum = 0;

    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) continue;
        if (p.code != PULSE_CODE_TICK) continue;
        uint64_t now = ClockCycles();

        if (k < 0) {                                  /* idle: check for a new request */
            pthread_mutex_lock(&g_lock);
            if (g_start_pending) {
                rq = g_req; g_start_pending = 0;
                memset(&work, 0, sizeof work);
                work.scan_id         = rq.accepted_id;
                work.state           = ST_SCANNING;
                work.driver_pid      = my_pid;
                work.acq_priority    = ACQ_PRIORITY;
                work.jitter_limit_us = (rq.fault == FAULT_TIGHT_JITTER)
                                       ? QC_TIGHT_JITTER_US : g_jitter_max_us;
                work.step_min_us     = 1e12;
                work.fill_kohm       = sim_fill_kohm(&rq);
                k = 0; last = now; sum = 0;
            }
            pthread_mutex_unlock(&g_lock);
            continue;
        }

        /* hardware cycle timing evidence */
        if (k > 0) {
            double dt_us = (now - last) * 1e6 / cps;
            double jit   = fabs(dt_us - PSTAT_STEP_NS / 1000.0);
            if (dt_us < work.step_min_us) work.step_min_us = dt_us;
            if (dt_us > work.step_max_us) work.step_max_us = dt_us;
            if (jit   > work.jitter_max_us) work.jitter_max_us = jit;
            sum += dt_us;
        }
        last = now;

        for (int ch = 0; ch < PSTAT_NCH; ch++)
            work.curve_ua[ch][k] = (float)sim_current(ch, k, &rq);

        k++;
        if (k == PSTAT_NSTEPS) {
            work.step_mean_us = sum / (PSTAT_NSTEPS - 1);
            finish_scan(&work);
            pthread_mutex_lock(&g_lock);
            g_res = work;
            pthread_mutex_unlock(&g_lock);
            k = -1;
        } else {
            pthread_mutex_lock(&g_lock);
            g_res.step_progress   = (uint32_t)k;
            g_res.jitter_max_us   = work.jitter_max_us;
            g_res.jitter_limit_us = work.jitter_limit_us;
            pthread_mutex_unlock(&g_lock);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Resource-manager handlers                                         */
/* ------------------------------------------------------------------ */
static char g_text[1024];

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb) {
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    pthread_mutex_lock(&g_lock);
    pstat_result_t r = g_res;
    pthread_mutex_unlock(&g_lock);

    static const char *st[] = { "IDLE", "SCANNING", "DONE" };
    int len = snprintf(g_text, sizeof g_text,
        "pstat: pid=%d sched=%df(SCHED_FIFO) scan=#%u state=%s(%u/%d) qc=%s\n"
        "  peak tPSA=%.3f uA  fPSA=%.3f uA  control=%.3f uA (raw ctrl=%.3f uA)\n"
        "  fill=%.1f kOhm  noise=%.3f uA  drift=%.3f uA\n"
        "  step period: mean=%.1f us  min=%.1f us  max=%.1f us  max jitter=%.1f / %.1f us\n",
        r.driver_pid, r.acq_priority, r.scan_id, st[r.state % 3], r.step_progress, PSTAT_NSTEPS,
        pstat_qc_str(r.qc), r.peak_ua[0], r.peak_ua[1], r.peak_ua[2], r.ctrl_ua,
        r.fill_kohm, r.noise_ua, r.drift_ua,
        r.step_mean_us, r.step_min_us, r.step_max_us, r.jitter_max_us, r.jitter_limit_us);

    off_t off = ocb->offset;
    if (off >= len) { _IO_SET_READ_NBYTES(ctp, 0); return _RESMGR_NPARTS(0); }
    size_t n = (size_t)(len - off);
    if (n > msg->i.nbytes) n = msg->i.nbytes;
    SETIOV(ctp->iov, g_text + off, n);
    ocb->offset += n;
    _IO_SET_READ_NBYTES(ctp, n);
    return _RESMGR_NPARTS(1);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb) {
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) return status;

    void *data = _DEVCTL_DATA(msg->i);
    int nbytes = 0;

    switch (msg->i.dcmd) {
    case DCMD_PSTAT_START: {
        pstat_start_t *s = data;
        if (s->fault >= FAULT_NFAULTS || s->true_tpsa_ngml < 0 || s->true_fpsa_ngml < 0)
            return EINVAL;
        pthread_mutex_lock(&g_lock);
        if (g_res.state == ST_SCANNING || g_start_pending) {
            pthread_mutex_unlock(&g_lock);
            return EBUSY;
        }
        uint32_t id = ++g_next_id;
        s->accepted_id = id;
        g_req = *s;
        /* Immediately clear prior scan peaks so stale numbers cannot be read while scanning */
        memset(&g_res, 0, sizeof g_res);
        g_res.state           = ST_SCANNING;
        g_res.scan_id         = id;
        g_res.driver_pid      = (int32_t)getpid();
        g_res.acq_priority    = ACQ_PRIORITY;
        g_res.jitter_limit_us = (s->fault == FAULT_TIGHT_JITTER)
                                ? QC_TIGHT_JITTER_US : g_jitter_max_us;
        g_start_pending = 1;
        pthread_mutex_unlock(&g_lock);
        nbytes = sizeof(*s);
        break;
    }
    case DCMD_PSTAT_RESULT:
        pthread_mutex_lock(&g_lock);
        memcpy(data, &g_res, sizeof g_res);
        pthread_mutex_unlock(&g_lock);
        nbytes = sizeof g_res;
        break;
    default:
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.ret_val = EOK;
    msg->o.nbytes  = nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + nbytes);
}

/* ------------------------------------------------------------------ */
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    int opt;
    while ((opt = getopt(argc, argv, "j:")) != -1)
        if (opt == 'j') g_jitter_max_us = atof(optarg);

    g_res.driver_pid      = (int32_t)getpid();
    g_res.acq_priority    = ACQ_PRIORITY;
    g_res.jitter_limit_us = g_jitter_max_us;

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("pstat: dispatch_create"); return EXIT_FAILURE; }

    resmgr_attr_t rattr; memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max   = 1;
    rattr.msg_max_size = sizeof(io_devctl_t) + sizeof(pstat_result_t) + 64;

    static resmgr_connect_funcs_t cfuncs;
    static resmgr_io_funcs_t      iofuncs;
    static iofunc_attr_t          attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read   = io_read;
    iofuncs.devctl = io_devctl;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, PSTAT_PATH, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) == -1) {
        perror("pstat: resmgr_attach");
        return EXIT_FAILURE;
    }

    /* high-priority, FIFO acquisition thread */
    pthread_attr_t ta; pthread_attr_init(&ta);
    pthread_attr_setinheritsched(&ta, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&ta, SCHED_FIFO);
    struct sched_param sp = { .sched_priority = ACQ_PRIORITY };
    pthread_attr_setschedparam(&ta, &sp);
    pthread_t th;
    if (pthread_create(&th, &ta, acq_thread, NULL) != EOK) {
        fprintf(stderr, "pstat: cannot create acquisition thread (need root for prio %d?)\n", ACQ_PRIORITY);
        return EXIT_FAILURE;
    }

    printf("pstat: %s ready (pid %d, acq prio %d SCHED_FIFO, step %d us)\n",
           PSTAT_PATH, (int)getpid(), ACQ_PRIORITY, PSTAT_STEP_NS / 1000);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        ctp = dispatch_block(ctp);
        if (ctp) dispatch_handler(ctp);
    }
    return EXIT_SUCCESS;
}
