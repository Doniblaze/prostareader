/* Host unit tests for the triage rules (no QNX needed). */
#include <math.h>
#include <stdio.h>
#include "triage.h"

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } else printf("ok:   %s\n", msg); } while (0)

int main(void) {
    patient_t blk58 = { 58, 1, 0 }, gen45 = { 45, 0, 0 }, blk72 = { 72, 1, 1 };

    CHECK(age_threshold(&blk58) == 4.0, "Black 58y threshold = 4.0 (Morgan 1996)");
    CHECK(age_threshold(&gen45) == 2.5, "General 45y threshold = 2.5 (Oesterling 1993)");
    CHECK(age_threshold(&blk72) == 5.5, "Black 72y threshold = 5.5");

    /* inverse Langmuir round trip */
    double imax = 2.0, kd = 10.0, c = 6.5, peak = imax * c / (kd + c);
    CHECK(fabs(conc_from_peak(peak, imax, kd) - c) < 1e-9, "conc_from_peak inverts Langmuir");
    CHECK(conc_from_peak(0.0, imax, kd) == 0.0, "zero peak -> 0 ng/mL");
    CHECK(conc_from_peak(1.95, imax, kd) < 0, "saturated peak -> above range");

    CHECK(triage_eval(1.2, 0.4, 0, &gen45).band == BAND_GREEN, "1.2 ng/mL at 45y -> GREEN");
    CHECK(triage_eval(6.8, 2.2, 0, &blk58).band == BAND_AMBER, "6.8 with 32% free -> AMBER (BPH-like)");
    CHECK(triage_eval(7.5, 0.6, 0, &blk58).band == BAND_RED,   "7.5 with 8% free -> RED");
    CHECK(triage_eval(12.0, 4.0, 0, &blk58).band == BAND_RED,  "12 ng/mL -> RED");
    CHECK(triage_eval(42.0, 3.0, 0, &blk72).band == BAND_URGENT, "42 ng/mL -> URGENT");
    CHECK(triage_eval(0, 0, 1, &blk72).band == BAND_URGENT,    "above range -> URGENT");
    CHECK(triage_eval(5.0, -1, 0, &blk58).band == BAND_RED,    "raised, no free PSA -> RED (conservative)");

    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL PASSED", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
