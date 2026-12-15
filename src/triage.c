/* triage.c - see triage.h. SCREENING TRIAGE ONLY - NOT A DIAGNOSIS. */
#include "triage.h"

#define MAX_FRACTION 0.93   /* above 93% of IMAX the isotherm is too flat to invert reliably */

double conc_from_peak(double peak_ua, double imax_ua, double kd_ngml) {
    if (peak_ua <= 0.0) return 0.0;
    if (peak_ua >= MAX_FRACTION * imax_ua) return -1.0;
    return kd_ngml * peak_ua / (imax_ua - peak_ua);
}

double age_threshold(const patient_t *p) {
    static const double general[4] = { 2.5, 3.5, 4.5, 6.5 };  /* Oesterling 1993 */
    static const double black[4]   = { 2.0, 4.0, 4.5, 5.5 };  /* Morgan 1996     */
    const double *t = p->high_risk_ancestry ? black : general;
    if (p->age < 50) return t[0];
    if (p->age < 60) return t[1];
    if (p->age < 70) return t[2];
    return t[3];
}

const char *band_str(band_t b) {
    switch (b) {
    case BAND_GREEN:  return "GREEN";
    case BAND_AMBER:  return "AMBER";
    case BAND_RED:    return "RED";
    case BAND_URGENT: return "URGENT";
    default:          return "INVALID";
    }
}

triage_t triage_eval(double tpsa, double fpsa, int above_range, const patient_t *p) {
    triage_t t = { tpsa, fpsa, -1.0, age_threshold(p), above_range, BAND_INVALID, "" };

    if (above_range || tpsa >= 20.0) {
        t.band   = BAND_URGENT;
        t.advice = "Very high PSA. Refer to a urologist/hospital promptly. Screening triage, not a diagnosis.";
        return t;
    }
    if (tpsa > 0.0 && fpsa >= 0.0 && fpsa <= tpsa)
        t.pct_free = 100.0 * fpsa / tpsa;

    if (tpsa < t.threshold_ngml) {
        t.band   = BAND_GREEN;
        t.advice = (p->family_history || p->high_risk_ancestry)
            ? "Below age-specific reference. Higher-risk profile: retest in 12 months."
            : "Below age-specific reference. Retest in 2 years or as advised.";
        return t;
    }
    if (tpsa < 10.0 && t.pct_free > 25.0) {
        t.band   = BAND_AMBER;
        t.advice = "Raised PSA with high free fraction (often benign enlargement or infection). "
                   "Repeat test in 6-8 weeks; see a clinician if symptoms.";
        return t;
    }
    t.band   = BAND_RED;
    t.advice = "Raised PSA with risk features. Confirm with a lab PSA and refer to a urologist "
               "for MRI/biopsy assessment. Screening triage, not a diagnosis.";
    return t;
}
