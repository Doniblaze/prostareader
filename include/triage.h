/*
 * triage.h - PSA risk-triage rules (pure C, no QNX dependencies so it can be
 * unit-tested on any host).  SCREENING TRIAGE ONLY - NOT A DIAGNOSIS.
 *
 * Evidence used (verify before clinical use):
 *  - Age-specific PSA reference ranges, general population:
 *      Oesterling JE et al., JAMA 1993  -> 2.5 / 3.5 / 4.5 / 6.5 ng/mL
 *  - Age-specific PSA reference ranges, Black men:
 *      Morgan TO et al., NEJM 1996      -> 2.0 / 4.0 / 4.5 / 5.5 ng/mL
 *  - Percent free PSA (tPSA 4-10 ng/mL), <=25% cutoff ~95% sensitivity:
 *      Catalona WJ et al., JAMA 1998
 *  - PSA >= 20 ng/mL = high-risk group (D'Amico risk classification)
 *  - Guidelines advise REPEATING an elevated PSA before escalation.
 */
#ifndef TRIAGE_H
#define TRIAGE_H

typedef struct {
    int age;
    int high_risk_ancestry;   /* African / Black ancestry */
    int family_history;       /* first-degree relative with prostate cancer */
} patient_t;

typedef enum { BAND_GREEN = 0, BAND_AMBER, BAND_RED, BAND_URGENT, BAND_INVALID } band_t;

typedef struct {
    double tpsa_ngml;
    double fpsa_ngml;
    double pct_free;          /* -1 if not computable */
    double threshold_ngml;    /* age/ancestry-specific upper reference */
    int    above_range;       /* signal saturated the strip */
    band_t band;
    const char *advice;
} triage_t;

/* Inverse Langmuir: concentration from baseline-corrected peak current.
 * Returns -1 if above the measuring range. */
double conc_from_peak(double peak_ua, double imax_ua, double kd_ngml);

double age_threshold(const patient_t *p);

triage_t triage_eval(double tpsa, double fpsa, int above_range, const patient_t *p);

const char *band_str(band_t b);

#endif
