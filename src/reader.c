/*
 * reader.c - triage application + clinical/RTOS HTTP dashboard (port 8080).
 *
 * Runs at normal priority (10r), isolated from acquisition (/dev/pstat, 50f).
 * It can only obtain peak currents from /dev/pstat *after* the driver's QC
 * has passed. If this process crashes mid-scan, guardian respawns it in ~1-2 ms
 * while /dev/pstat finishes the 100-step hardware pulse sweep uninterrupted.
 *
 * RESEARCH PROTOTYPE - simulated strip, NOT a medical device.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include "pstat.h"
#include "triage.h"
#include "dashboard.h"

#define PORT        8080
#define REQ_CTX_FILE "/tmp/pr_active_req.dat"

typedef struct {
    uint32_t  scan_id;
    int32_t   driver_pid;
    patient_t patient;
} active_ctx_t;

static int      g_fd = -1;
static int32_t  g_driver_pid = 0;
static char     g_json[28672];
static char     g_os_info[128] = "QNX 8.0.0 x86_64";

static int open_pstat(void) {
    for (int i = 0; i < 50; i++) {             /* driver may still be starting */
        int fd = open(PSTAT_PATH, O_RDWR);
        if (fd >= 0) return fd;
        usleep(100000);
    }
    return -1;
}

/* Resilient devctl wrapper: reopens /dev/pstat if the driver restarted. */
static int pstat_call(int dcmd, void *buf, size_t sz) {
    if (g_fd < 0) g_fd = open_pstat();
    if (g_fd < 0) return EBADF;
    int err = devctl(g_fd, dcmd, buf, sz, NULL);
    if (err == EBADF || err == ENOSYS || err == ENXIO || err == EIO) {
        close(g_fd);
        g_fd = open_pstat();
        if (g_fd < 0) return err;
        err = devctl(g_fd, dcmd, buf, sz, NULL);
    }
    return err;
}

static double read_respawn_ms(void) {
    double v = 0.0;
    FILE *f = fopen("/tmp/pr_respawn.txt", "r");
    if (f) {
        if (fscanf(f, "%lf", &v) != 1) v = 0.0;
        fclose(f);
    } else {
        const char *e = getenv("PR_RESPAWN_MS");
        if (e) v = atof(e);
    }
    return v;
}

static void save_ctx(uint32_t scan_id, int32_t driver_pid, const patient_t *p) {
    active_ctx_t ctx = { scan_id, driver_pid, *p };
    FILE *f = fopen(REQ_CTX_FILE, "wb");
    if (f) { fwrite(&ctx, sizeof ctx, 1, f); fclose(f); }
}

static int load_ctx(uint32_t scan_id, int32_t driver_pid, patient_t *out) {
    active_ctx_t ctx;
    FILE *f = fopen(REQ_CTX_FILE, "rb");
    if (!f) return 0;
    size_t n = fread(&ctx, sizeof ctx, 1, f);
    fclose(f);
    if (n == 1 && ctx.scan_id == scan_id && (driver_pid == 0 || ctx.driver_pid == driver_pid)) {
        *out = ctx.patient;
        return 1;
    }
    return 0;
}

static double param(const char *q, const char *key, double def) {
    char pat[32]; snprintf(pat, sizeof pat, "%s=", key);
    for (const char *s = q; s && (s = strstr(s, pat)); s++)
        if (s == q || s[-1] == '&' || s[-1] == '?') return atof(s + strlen(pat));
    return def;
}

static const char *state_str(uint32_t st) {
    if (st == ST_SCANNING) return "SCANNING";
    if (st == ST_DONE)     return "DONE";
    return "IDLE";
}

static triage_t evaluate_result(const pstat_result_t *r, const patient_t *p) {
    if (r->state != ST_DONE) {
        return (triage_t){ -1, -1, -1, age_threshold(p), 0, BAND_INVALID,
            r->state == ST_SCANNING
                ? "Acquiring 100-step DPV sweep via QNX priority-50 timer pulses..."
                : "Insert a strip to begin." };
    }
    if (r->qc != QC_PASS) {
        const char *msg = "Strip rejected by driver quality control. No PSA value released. Discard and insert a fresh strip.";
        switch (r->qc) {
        case QC_NOT_FILLED:
            msg = "Insufficient sample volume detected (fill impedance > 50 kOhm). No PSA value released. Apply sample to a new strip.";
            break;
        case QC_NONSPECIFIC:
            msg = "Non-specific current detected on unfunctionalized control channel (> 0.10 uA). Strip fouled; repeat with a fresh strip.";
            break;
        case QC_DRIFT:
            msg = "Ag/AgCl reference baseline drift exceeded 0.25 uA limit. Electrochemical baseline unstable; repeat with a new strip.";
            break;
        case QC_ELECTRODE_DEFECT:
            msg = "Working electrode noise RMS exceeded 0.08 uA limit (cracked/defective trace). Replace strip.";
            break;
        case QC_TIMING_VIOLATION:
            msg = "RTOS step-to-step pulse jitter exceeded deadline. Capacitive decay sampling invalidated; driver blocked numeric release.";
            break;
        case QC_WRONG_PEAK:
            msg = "Redox peak shifted outside -250 mV +/- 50 mV window. Check reference contact and retest.";
            break;
        default: break;
        }
        return (triage_t){ -1, -1, -1, age_threshold(p), 0, BAND_INVALID, msg };
    }
    double tp = conc_from_peak(r->peak_ua[CH_TPSA], CAL_IMAX_UA_TPSA, CAL_KD_NGML_TPSA);
    double fp = conc_from_peak(r->peak_ua[CH_FPSA], CAL_IMAX_UA_FPSA, CAL_KD_NGML_FPSA);
    int above = (tp < 0);
    double tp_val = above ? CAL_MAX_TPSA_NGML : tp;
    double fp_val = (fp < 0) ? CAL_KD_NGML_FPSA * 10.0 : fp;
    if (!above && fp_val > tp_val) fp_val = tp_val;
    return triage_eval(tp_val, fp_val, above, p);
}

static void build_json(const pstat_result_t *r, const triage_t *t) {
    const char *restarts = getenv("PR_RESTARTS");
    double respawn_ms = read_respawn_ms();
    int n = snprintf(g_json, sizeof g_json,
        "{\"scan_id\":%u,\"state\":\"%s\",\"step_progress\":%u,\"qc\":\"%s\","
        "\"band\":\"%s\",\"advice\":\"%s\","
        "\"tpsa\":%.3f,\"fpsa\":%.3f,\"pct_free\":%.2f,\"threshold\":%.2f,\"above_range\":%d,"
        "\"fill_kohm\":%.2f,\"noise_ua\":%.4f,\"drift_ua\":%.4f,\"ctrl_ua\":%.4f,"
        "\"peak_tpsa_ua\":%.4f,\"peak_fpsa_ua\":%.4f,\"peak_e_mv\":%.1f,"
        "\"step_mean_us\":%.2f,\"step_min_us\":%.2f,\"step_max_us\":%.2f,"
        "\"jitter_max_us\":%.2f,\"jitter_limit_us\":%.2f,"
        "\"pid\":%d,\"driver_pid\":%d,\"acq_prio\":%d,"
        "\"restarts\":%s,\"respawn_ms\":%.2f,\"os\":\"%s\",\"curves\":[",
        r->scan_id, state_str(r->state), r->step_progress, pstat_qc_str(r->qc),
        band_str(t->band), t->advice,
        t->tpsa_ngml, t->fpsa_ngml, t->pct_free, t->threshold_ngml, t->above_range,
        r->fill_kohm, r->noise_ua, r->drift_ua, r->ctrl_ua,
        r->peak_ua[CH_TPSA], r->peak_ua[CH_FPSA], r->peak_e_mv[CH_TPSA],
        r->step_mean_us, r->step_min_us, r->step_max_us,
        r->jitter_max_us, r->jitter_limit_us > 0 ? r->jitter_limit_us : 2000.0,
        (int)getpid(), r->driver_pid, r->acq_priority > 0 ? r->acq_priority : 50,
        restarts ? restarts : "0", respawn_ms, g_os_info);
    for (int ch = 0; ch < PSTAT_NCH; ch++) {
        n += snprintf(g_json + n, sizeof g_json - n, "%s[", ch ? "," : "");
        for (int k = 0; k < PSTAT_NSTEPS; k++)
            n += snprintf(g_json + n, sizeof g_json - n, "%s%.4f", k ? "," : "", r->curve_ua[ch][k]);
        n += snprintf(g_json + n, sizeof g_json - n, "]");
    }
    snprintf(g_json + n, sizeof g_json - n, "]}");
}

/* Start a scan asynchronously (used by UI for live progress + mid-scan crash demo). */
static int start_async_scan(const char *query, uint32_t *out_id) {
    patient_t p = { (int)param(query, "age", 58), (int)param(query, "afr", 1), (int)param(query, "fh", 0) };
    pstat_start_t s = { param(query, "tpsa", 6.5), param(query, "fpsa", 0.9), (uint32_t)param(query, "fault", 0), 0 };

    int err;
    for (int tries = 0; (err = pstat_call(DCMD_PSTAT_START, &s, sizeof s)) == EBUSY && tries < 40; tries++)
        usleep(50000);
    if (err != EOK || s.accepted_id == 0) return -1;

    pstat_result_t r;
    if (pstat_call(DCMD_PSTAT_RESULT, &r, sizeof r) == EOK)
        g_driver_pid = r.driver_pid;

    save_ctx(s.accepted_id, g_driver_pid, &p);
    *out_id = s.accepted_id;
    return 0;
}

/* Synchronous scan + triage (used by tests/scan_smoke.py and /scan API). */
static int do_scan(const char *query) {
    patient_t p = { (int)param(query, "age", 55), (int)param(query, "afr", 1), (int)param(query, "fh", 0) };
    uint32_t expected_id = 0;
    if (start_async_scan(query, &expected_id) != 0) return -1;

    pstat_result_t r;
    memset(&r, 0, sizeof r);
    for (int i = 0; i < 120; i++) {          /* scan takes ~1.0 s; time out at 6 s */
        usleep(50000);
        if (pstat_call(DCMD_PSTAT_RESULT, &r, sizeof r) != EOK) return -1;
        /* Strictly match BOTH driver_pid and accepted_id for freshness safety */
        if (g_driver_pid && r.driver_pid != g_driver_pid) return -1;
        if (r.scan_id == expected_id && r.state == ST_DONE) break;
    }
    if (r.scan_id != expected_id || r.state != ST_DONE) return -1;

    triage_t t = evaluate_result(&r, &p);
    build_json(&r, &t);
    printf("reader(pid %d): scan #%u qc=%s band=%s tPSA=%.2f jitter=%.1fus\n",
           (int)getpid(), r.scan_id, pstat_qc_str(r.qc), band_str(t.band), t.tpsa_ngml, r.jitter_max_us);
    return 0;
}

/* Live status poll: reads current driver state directly (survives reader crash & respawn). */
static int do_status(const char *query) {
    pstat_result_t r;
    if (pstat_call(DCMD_PSTAT_RESULT, &r, sizeof r) != EOK) return -1;

    /* Detect driver restart and prevent stale context reuse */
    if (g_driver_pid != 0 && r.driver_pid != g_driver_pid)
        unlink(REQ_CTX_FILE);
    g_driver_pid = r.driver_pid;

    uint32_t want_id = (uint32_t)param(query, "id", 0);
    patient_t p = { (int)param(query, "age", 58), (int)param(query, "afr", 1), (int)param(query, "fh", 0) };
    load_ctx(r.scan_id, r.driver_pid, &p);

    if (want_id != 0 && r.scan_id != want_id) {
        /* Driver restarted or different scan superseded request */
        triage_t t = { -1, -1, -1, age_threshold(&p), 0, BAND_INVALID,
                       "Driver reset or scan superseded. Previous values cleared; start a new scan." };
        pstat_result_t blank = r;
        memset(blank.peak_ua, 0, sizeof blank.peak_ua);
        build_json(&blank, &t);
        return 0;
    }

    triage_t t = evaluate_result(&r, &p);
    build_json(&r, &t);
    return 0;
}

static void reply(int c, const char *status, const char *type, const char *body, size_t len) {
    char h[256];
    int n = snprintf(h, sizeof h, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n", status, type, len);
    write(c, h, n);
    for (size_t off = 0; off < len;) {
        ssize_t w = write(c, body + off, len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    struct utsname u;
    if (uname(&u) == 0)
        snprintf(g_os_info, sizeof g_os_info, "%.32s %.32s (%.32s)", u.sysname, u.release, u.machine);

    g_fd = open_pstat();
    if (g_fd < 0) { perror("reader: open " PSTAT_PATH); return EXIT_FAILURE; }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 16) < 0) { perror("reader: bind"); return EXIT_FAILURE; }
    printf("reader: dashboard on http://<target-ip>:%d/  (pid %d, %s)\n", PORT, (int)getpid(), g_os_info);

    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        char req[2048] = {0};
        ssize_t n = read(c, req, sizeof req - 1);
        if (n <= 0) { close(c); continue; }

        char *path = strchr(req, ' ');
        if (!path) { close(c); continue; }
        path++;
        char *sp = strchr(path, ' '); if (sp) *sp = 0;

        if (strcmp(path, "/") == 0) {
            reply(c, "200 OK", "text/html; charset=utf-8", DASHBOARD_HTML, sizeof DASHBOARD_HTML - 1);
        } else if (strncmp(path, "/start", 6) == 0) {
            const char *qs = strchr(path, '?');
            uint32_t id = 0;
            if (start_async_scan(qs ? qs + 1 : "", &id) == 0) {
                char out[160];
                int len = snprintf(out, sizeof out,
                    "{\"accepted_id\":%u,\"state\":\"SCANNING\",\"pid\":%d,\"driver_pid\":%d}",
                    id, (int)getpid(), g_driver_pid);
                reply(c, "200 OK", "application/json", out, (size_t)len);
            } else {
                reply(c, "503 Service Unavailable", "application/json", "{\"error\":\"busy_or_driver_down\"}", 31);
            }
        } else if (strncmp(path, "/scan", 5) == 0) {
            const char *qs = strchr(path, '?');
            if (do_scan(qs ? qs + 1 : "") == 0)
                reply(c, "200 OK", "application/json", g_json, strlen(g_json));
            else
                reply(c, "503 Service Unavailable", "text/plain", "scan failed\n", 12);
        } else if (strncmp(path, "/status", 7) == 0) {
            const char *qs = strchr(path, '?');
            if (do_status(qs ? qs + 1 : "") == 0)
                reply(c, "200 OK", "application/json", g_json, strlen(g_json));
            else
                reply(c, "503 Service Unavailable", "application/json", "{\"error\":\"driver_unavailable\"}", 30);
        } else if (strcmp(path, "/crash") == 0) {
            reply(c, "200 OK", "text/plain", "crashing\n", 9);
            close(c);
            fprintf(stderr, "reader(pid %d): deliberate SIGABRT requested\n", (int)getpid());
            abort();                          /* guardian will respawn us in ~1-2 ms */
        } else {
            reply(c, "404 Not Found", "text/plain", "not found\n", 10);
        }
        close(c);
    }
}
