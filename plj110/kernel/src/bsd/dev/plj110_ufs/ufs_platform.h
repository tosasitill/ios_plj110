#pragma once
#include <stdint.h>
/* Log180 qualified G5/FAST/RateB/2 lanes. PLJ110 defaults to that ceiling;
 * plj110_arg still honors ug=0 (off), ug=4 and ug=5 explicitly. */
#define PLJ110U_DEFAULT_HIGH_GEAR 5
/* Lock order: native UFS mutex -> DVFSRC mutex. Setup releases the DVFSRC
 * mutex before entering UFS. The UFS vote is monotonic for the whole boot;
 * no release/downscale API while the link could still run at G4/G5. */
int plj110_vcore_ufs_hold(uint32_t snapshot[3]); /* before/after SW_REQ, current */
int plj110_vcore_ufs_ok(void);
/* Read-only controller snapshot: BASIC, SW_REQ, CUR_TAR_GEAR. No INIT/vote. */
int plj110_vcore_ufs_check(uint32_t snapshot[3]);
void plj110_ufs_late_high(void);
/* After late_high: switch the host to MCQ (plj110_ufs_mcq=0 keeps legacy). */
void plj110_ufs_mcq_start(void);
/* Normal pre-panic context only; formats retained state, no hardware access. */
void plj110_ufs_boot_failure(char *out, unsigned capacity);
