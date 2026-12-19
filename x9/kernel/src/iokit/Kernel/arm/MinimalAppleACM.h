/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACM.h — Opt-in software AppleCredentialManager IOKit driver
 * (integrated from TongHuaQWQ/MinimalAppleACM for PLJ110 PLJ110 XNU).
 *
 * Controlled by boot-arg `acm` (defaults to 3 on PLJ110 when omitted):
 *   0           : disabled, zero IORegistry service published
 *   1           : publish with isolated node name "MinimalAppleACM" (local test)
 *   2           : publish as "AppleCredentialManager" in audit-only mode
 *                 (records MinimalACMAudit, all commands Fail-Closed)
 *   3 (PLJ110 def)  : publish as "AppleCredentialManager" with verified minimal
 *                 protocol support (context lifecycle, policy, data, env pool)
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-time probe entry called from PLJ110PlatformExpert::start(). */
void minimal_appleacm_probe(void);

/*
 * Diagnostic stats array:
 *   [0] = state (0=disabled, 1=started, <0=init error)
 *   [1] = mode  (boot-arg acm)
 *   [2] = total opened user clients
 *   [3] = total extPerformCommand calls (selector 0)
 *   [4] = total extDoubleClick calls    (selector 1)
 *   [5] = total extGetLoggingLevel      (selector 2)
 *   [6] = unique audited command opcodes
 *   [7] = reserved
 */
extern volatile int32_t minimal_appleacm_stats[8];

#ifdef __cplusplus
}
#endif
