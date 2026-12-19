#!/usr/bin/env python3
"""Host ownership checks for the real call reducers/encoder; no MD or device I/O."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DEV = ROOT / 'plj110/kernel/src/bsd/dev'

HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "plj110_call_state.h"

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d %s\n", __func__, __LINE__, #cond); return 1; } } while (0)

static struct plj110cw_progress progress(uint32_t id, unsigned direction, unsigned mode,
                                     unsigned event, unsigned cause) {
    struct plj110cw_progress c;
    memset(&c, 0, sizeof(c));
    c.valid = 1; c.mask = 2; c.id = id; c.direction = direction; c.mode = mode;
    c.event = event; c.number.valid = 1; c.number.presentation = 0;
    if (cause) { c.has_cause = 1; c.cause = cause; }
    return c;
}
static struct plj110cw_incoming incoming(uint32_t id, uint32_t sequence) {
    struct plj110cw_incoming c;
    memset(&c, 0, sizeof(c));
    c.call_id = id; c.sequence = sequence; c.mode = 20; c.sim = 1;
    c.mask = 2; c.response_mask = 2; c.txid = 7;
    return c;
}
static struct plj110cw_dial_profile profile(void) {
    struct plj110cw_dial_profile p = {1, 2, 1, 0, 0, 0};
    return p;
}
static struct plj110cw_progress progress_m(uint32_t id, unsigned direction, unsigned mode,
                                       unsigned event, unsigned cause, unsigned mask) {
    struct plj110cw_progress c = progress(id, direction, mode, event, cause);
    c.mask = mask;
    return c;
}
static struct plj110cw_dial_profile profile_sim1(void) {
    struct plj110cw_dial_profile p = {0, 2, 1, 0, 0, 0};
    return p;
}
static unsigned qmi_dial_req(uint8_t *b, const char *digits) {
    unsigned dl = (unsigned)strlen(digits), n = 7 + 3 + dl;
    memset(b, 0, n); b[1] = 5; b[3] = 0x20;
    b[5] = (uint8_t)(n - 7); b[6] = (uint8_t)((n - 7) >> 8);
    b[7] = 1; b[8] = (uint8_t)dl; b[9] = (uint8_t)(dl >> 8);
    memcpy(b + 10, digits, dl);
    return n;
}

static int outbound_lifecycle_and_late_end(void) {
    struct plj110cw_outbound_state s; memset(&s, 0, sizeof(s));
    struct plj110cw_progress c = progress(9, 0, 0, 130, 0);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1);
    CHECK(s.seen && !s.ended && s.ios_state == 1 && s.epoch == 1);
    c = progress(9, 0, 20, 2, 0);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.ios_state == 5);
    c = progress(9, 0, 20, 132, 0);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.ios_state == 3);
    c = progress(9, 0, 20, 133, 16);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.ended && s.ios_state == 9);
    CHECK(s.end_reason.known && s.end_reason.apple == 145);
    uint64_t revision = s.revision;
    c = progress(9, 0, 20, 2, 0);
    CHECK(plj110cw_outbound_apply(&s, &c) == 0 && s.revision == revision && s.ended);
    unsigned id; CHECK(plj110cw_outbound_id(&s, &id) == 0);
    puts("PASS outbound_lifecycle_and_late_end"); return 0;
}
static int mt_cannot_adopt_mo(void) {
    struct plj110cw_outbound_state s; memset(&s, 0, sizeof(s));
    struct plj110cw_progress c = progress(9, 0, 0, 130, 0);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1);
    c = progress(9, 1, 20, 132, 0);
    CHECK(plj110cw_outbound_apply(&s, &c) == -1 && s.blocked);
    struct plj110cw_outbound_state fresh; memset(&fresh, 0, sizeof(fresh));
    c = progress(3, 1, 20, 0, 0);
    CHECK(plj110cw_outbound_apply(&fresh, &c) == -1 && fresh.blocked && !fresh.seen);
    puts("PASS mt_cannot_adopt_mo"); return 0;
}
static int inbound_lifecycle_and_new_epoch(void) {
    struct plj110cw_inbound_state s; memset(&s, 0, sizeof(s));
    struct plj110cw_incoming cmd = incoming(4, 100);
    CHECK(plj110cw_inbound_begin(&s, &cmd) == 1 && s.pending && !s.seen);
    struct plj110cw_progress c = progress(4, 1, 20, 0, 0);
    CHECK(plj110cw_inbound_apply(&s, &c) == 1 && s.seen && s.ios_state == 2 && s.epoch == 1);
    c = progress(4, 1, 20, 132, 0);
    CHECK(plj110cw_inbound_apply(&s, &c) == 1 && s.ios_state == 3);
    c = progress(4, 1, 20, 133, 16);
    CHECK(plj110cw_inbound_apply(&s, &c) == 1 && s.ended && s.ios_state == 9);
    uint64_t revision = s.revision;
    c = progress(4, 1, 20, 0, 0);
    CHECK(plj110cw_inbound_apply(&s, &c) == 0 && s.revision == revision && s.ended);
    cmd = incoming(5, 101);
    CHECK(plj110cw_inbound_begin(&s, &cmd) == 1 && s.pending && !s.ended && s.native_id == 5);
    puts("PASS inbound_lifecycle_and_new_epoch"); return 0;
}
static int dial_join_requires_owned_empty_baseline(void) {
    struct plj110cw_dial_profile p = profile();
    struct plj110cw_outbound_state s; memset(&s, 0, sizeof(s));
    struct plj110cw_dial_join j; memset(&j, 0, sizeof(j));
    CHECK(plj110cw_dial_join_begin(&j, &s, &p) == 0);
    s.count_known = 1; s.native_count = 1;
    CHECK(plj110cw_dial_join_begin(&j, &s, &p) == 0);
    s.native_count = 0; s.seen = 1; s.ended = 0; s.native_id = 9;
    CHECK(plj110cw_dial_join_begin(&j, &s, &p) == 0);
    s.ended = 1;
    CHECK(plj110cw_dial_join_begin(&j, &s, &p) == 1 && j.started);
    CHECK(plj110cw_dial_join_sent(&j, 0) == 0);
    CHECK(plj110cw_dial_join_sent(&j, 65535) == 0);
    CHECK(plj110cw_dial_join_sent(&j, 77) == 1);
    CHECK(plj110cw_dial_join_sent(&j, 78) == 0);
    unsigned id;
    CHECK(plj110cw_dial_join_id(&j, &s, &id) == 0);
    j.confirmed = 1;
    struct plj110cw_progress c = progress(10, 0, 0, 130, 0);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1);
    CHECK(plj110cw_dial_join_id(&j, &s, &id) == 1 && id == 10);
    puts("PASS dial_join_requires_owned_empty_baseline"); return 0;
}
static int calllist_encoder_fail_closed(void) {
    uint8_t out[32];
    struct plj110cw_end_reason reason = {1, 145};
    CHECK(plj110cw_calllist(out, sizeof(out), 1, 3, 1, 2, 0, &reason) == 0);
    CHECK(plj110cw_calllist(out, sizeof(out), 1, 4, 1, 2, 1, &reason) == 0);
    CHECK(plj110cw_calllist(out, sizeof(out), 1, 3, 0, 2, 1, &reason) == 0);
    CHECK(plj110cw_calllist(out, sizeof(out), 0, 3, 1, 2, 1, &reason) == 0);
    CHECK(plj110cw_calllist(out, sizeof(out), 256, 3, 1, 2, 1, &reason) == 0);
    unsigned n = plj110cw_calllist(out, sizeof(out), 1, 3, 1, 2, 1, &reason);
    CHECK(n == 18 && out[11] == 1 && out[12] == 3 && out[14] == 1 && out[15] == 2);
    n = plj110cw_calllist(out, sizeof(out), 1, 9, 2, 2, 1, &reason);
    CHECK(n == 25 && out[12] == 9 && out[14] == 2);
    struct plj110cw_end_reason unknown = {0, 0};
    n = plj110cw_calllist(out, sizeof(out), 1, 9, 2, 2, 1, &unknown);
    CHECK(n == 18);
    puts("PASS calllist_encoder_fail_closed"); return 0;
}
static int end_reason_only_proven_cause(void) {
    struct plj110cw_progress c = progress(9, 0, 20, 133, 16);
    struct plj110cw_end_reason r = plj110cw_end_reason_metadata(&c);
    CHECK(r.known && r.apple == 145);
    c = progress(9, 0, 20, 133, 17);
    r = plj110cw_end_reason_metadata(&c);
    CHECK(!r.known);
    c = progress(9, 0, 20, 132, 16);
    r = plj110cw_end_reason_metadata(&c);
    CHECK(!r.known);
    c = progress(9, 0, 0, 133, 16);
    r = plj110cw_end_reason_metadata(&c);
    CHECK(!r.known);
    puts("PASS end_reason_only_proven_cause"); return 0;
}
static int number_presentation_fail_closed(void) {
    struct plj110cw_number n; memset(&n, 0, sizeof(n));
    unsigned out;
    CHECK(plj110cw_number_presentation(&n, &out) == 0);
    n.valid = 1; n.presentation = 0;
    CHECK(plj110cw_number_presentation(&n, &out) == 1 && out == 0);
    n.presentation = 1;
    CHECK(plj110cw_number_presentation(&n, &out) == 1 && out == 1);
    n.presentation = 2;
    CHECK(plj110cw_number_presentation(&n, &out) == 1 && out == 2);
    n.presentation = 4;
    CHECK(plj110cw_number_presentation(&n, &out) == 1 && out == 2);
    n.presentation = 5;
    CHECK(plj110cw_number_presentation(&n, &out) == 0);
    puts("PASS number_presentation_fail_closed"); return 0;
}

static int sim1_dial_admitted_and_lifecycle(void) {
    struct plj110cw_dial_profile p1 = profile_sim1();
    CHECK(plj110cw_dial_profile_valid(&p1) == 1);
    uint8_t req[64]; unsigned rn = qmi_dial_req(req, "10086");
    uint8_t out[104];
    unsigned n = plj110cw_dial(req, rn, out, sizeof(out), &p1, 0);
    CHECK(n > 0 && out[8] == 1); /* SIM1 mask on the encoded 0901 */
    CHECK(plj110cw_native_dial(out, n, 2) == 1);
    struct plj110cw_dial_profile p2 = profile();
    n = plj110cw_dial(req, rn, out, sizeof(out), &p2, 0);
    CHECK(n > 0 && out[8] == 2 && plj110cw_native_dial(out, n, 2) == 1);
    /* Join on an owned empty baseline, then the SIM1 ECPI lifecycle. */
    struct plj110cw_outbound_state s; memset(&s, 0, sizeof(s));
    s.count_known = 1;
    struct plj110cw_dial_join j; memset(&j, 0, sizeof(j));
    CHECK(plj110cw_dial_join_begin(&j, &s, &p1) == 1 && j.started);
    CHECK(plj110cw_dial_join_sent(&j, 77) == 1);
    j.confirmed = 1;
    struct plj110cw_progress c = progress_m(10, 0, 0, 130, 0, 1);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.sim == 0 && s.native_id == 10);
    unsigned id;
    CHECK(plj110cw_dial_join_id(&j, &s, &id) == 1 && id == 10);
    c = progress_m(10, 0, 20, 132, 0, 1);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.ios_state == 3);
    c = progress_m(10, 0, 20, 133, 16, 1);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.ended);
    puts("PASS sim1_dial_admitted_and_lifecycle"); return 0;
}
static int sim1_dial_rejected_and_cross_sim_isolation(void) {
    struct plj110cw_dial_profile p1 = profile_sim1();
    struct plj110cw_dial_profile bad = {2, 2, 1, 0, 0, 0};
    CHECK(plj110cw_dial_profile_valid(&bad) == 0);
    bad = p1; bad.call_type = 9;
    CHECK(plj110cw_dial_profile_valid(&bad) == 0);
    uint8_t req[64]; unsigned rn = qmi_dial_req(req, "10086");
    uint8_t out[104];
    CHECK(plj110cw_dial(req, rn, out, sizeof(out), &p1, 1) == 0); /* a call is already known */
    unsigned n = plj110cw_dial(req, rn, out, sizeof(out), &p1, 0);
    CHECK(n > 0);
    out[8] = 3;
    CHECK(plj110cw_native_dial(out, n, 2) == 0); /* no such single-SIM mask */
    out[8] = 1;
    CHECK(plj110cw_native_dial(out, n, 1) == 0); /* device has two SIMs */
    /* Join refuses a non-empty baseline and an invalid profile. */
    struct plj110cw_outbound_state s; memset(&s, 0, sizeof(s));
    s.count_known = 1; s.native_count = 1;
    struct plj110cw_dial_join j; memset(&j, 0, sizeof(j));
    CHECK(plj110cw_dial_join_begin(&j, &s, &p1) == 0);
    s.native_count = 0;
    bad = p1; bad.sim = 2;
    CHECK(plj110cw_dial_join_begin(&j, &s, &bad) == 0);
    /* Cross-SIM isolation: SIM2 progress can neither adopt, advance,
     * end, nor poison the SIM1 epoch; after SIM1 ends, SIM2 may bind. */
    struct plj110cw_progress c = progress_m(5, 0, 0, 130, 0, 1);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.sim == 0 && s.epoch == 1);
    c = progress_m(9, 0, 0, 130, 0, 2);
    CHECK(plj110cw_outbound_apply(&s, &c) == 0 && !s.blocked && s.native_id == 5 && s.epoch == 1);
    c = progress_m(5, 0, 20, 133, 16, 2);
    CHECK(plj110cw_outbound_apply(&s, &c) == 0 && !s.ended && !s.blocked);
    c = progress_m(5, 0, 20, 132, 0, 2);
    CHECK(plj110cw_outbound_apply(&s, &c) == 0 && s.ios_state == 1 && !s.blocked);
    c = progress_m(5, 0, 20, 133, 16, 1);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.ended);
    c = progress_m(7, 0, 0, 130, 0, 2);
    CHECK(plj110cw_outbound_apply(&s, &c) == 1 && s.sim == 1 && s.epoch == 2 && s.native_id == 7);
    puts("PASS sim1_dial_rejected_and_cross_sim_isolation"); return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    struct { const char *name; int (*fn)(void); } cases[] = {
        {"outbound_lifecycle_and_late_end", outbound_lifecycle_and_late_end},
        {"mt_cannot_adopt_mo", mt_cannot_adopt_mo},
        {"inbound_lifecycle_and_new_epoch", inbound_lifecycle_and_new_epoch},
        {"dial_join_requires_owned_empty_baseline", dial_join_requires_owned_empty_baseline},
        {"calllist_encoder_fail_closed", calllist_encoder_fail_closed},
        {"end_reason_only_proven_cause", end_reason_only_proven_cause},
        {"number_presentation_fail_closed", number_presentation_fail_closed},
        {"sim1_dial_admitted_and_lifecycle", sim1_dial_admitted_and_lifecycle},
        {"sim1_dial_rejected_and_cross_sim_isolation", sim1_dial_rejected_and_cross_sim_isolation},
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++)
        if (!strcmp(argv[1], cases[i].name)) return cases[i].fn();
    return 2;
}
'''


class CallOwnerBoundaryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='plj110-call-host-')
        cls.dir = Path(cls.tmp.name)
        (cls.dir / 'harness.c').write_text(HARNESS)
        cc = os.environ.get('CC', 'clang')
        sdk = os.environ.get('SDKROOT')
        cmd = [cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
               '-I', str(DEV), str(cls.dir / 'harness.c'), '-o', str(cls.dir / 'harness')]
        if sdk:
            cmd[1:1] = ['-isysroot', sdk]
        build = subprocess.run(cmd, capture_output=True, text=True)
        if build.returncode:
            raise RuntimeError(build.stderr + build.stdout)
        cls.binary = cls.dir / 'harness'

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertIn(f'PASS {name}', result.stdout)

    def test_outbound_lifecycle_and_late_end_cannot_revive(self):
        self.run_case('outbound_lifecycle_and_late_end')

    def test_mt_progress_cannot_adopt_or_complete_mo(self):
        self.run_case('mt_cannot_adopt_mo')

    def test_inbound_lifecycle_and_new_epoch_after_end(self):
        self.run_case('inbound_lifecycle_and_new_epoch')

    def test_dial_join_requires_owned_empty_baseline_and_real_token(self):
        self.run_case('dial_join_requires_owned_empty_baseline')

    def test_calllist_encoder_requires_proven_technology_and_state(self):
        self.run_case('calllist_encoder_fail_closed')

    def test_end_reason_requires_proven_native_cause(self):
        self.run_case('end_reason_only_proven_cause')

    def test_number_presentation_does_not_disclose_unknown(self):
        self.run_case('number_presentation_fail_closed')

    def test_sim1_dial_admitted_and_lifecycle(self):
        self.run_case('sim1_dial_admitted_and_lifecycle')

    def test_sim1_dial_rejected_and_cross_sim_isolation(self):
        self.run_case('sim1_dial_rejected_and_cross_sim_isolation')

    def test_sim1_dial_admission_fences(self):
        source = (ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Calls.inc').read_text()
        self.assertIn('plj110c_sim1_dial_profile={0,2,1,0,0,0}', source)
        self.assertIn('plj110c_clients[slot].sim>1', source)
        self.assertNotIn('plj110c_clients[slot].sim!=1', source)
        self.assertIn('admitted on measured SIM%u route', source)
        # END shares the per-SIM identity/epoch discipline; only the MT
        # answer gate keeps the measured-SIM2-only fence.
        self.assertEqual(source.count('only the measured SIM2 mode20 subset'), 1)

    def test_publication_and_dial_submit_keep_runtime_fences(self):
        source = (ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Calls.inc').read_text()
        self.assertIn('c.bridge_generation!=p.bridge_generation', source)
        self.assertIn('!plj110c_bound_live(p.slot,p.sim,p.generation,p.binding)', source)
        self.assertIn('id!=p.id||direction!=p.direction||epoch!=p.epoch||revision!=p.revision', source)
        self.assertIn('plj110c_bind_pending(slot,true)||plj110c_dial_job.used', source)
        self.assertIn('!plj110cw_dial_join_begin(&join,&state,&profile)', source)
        self.assertIn('if(ios_state!=9||!same_call)return;', source)
        self.assertIn('technology=c.calllist_technology;', source)


if __name__ == '__main__':
    unittest.main(verbosity=2)
