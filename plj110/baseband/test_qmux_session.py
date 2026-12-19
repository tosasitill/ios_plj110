"""Exercise production board reset, QMUX close and release polling without a modem."""
from pathlib import Path
import subprocess
import tempfile
import unittest

PLJ110 = Path(__file__).resolve().parents[1]
BRIDGE = PLJ110 / 'baseband/qcom/baseband'
BOARD = PLJ110 / 'kernel/src/iokit/Kernel/arm/PLJ110Baseband.cpp'


def part(text, a, b):
    start = text.index(a)
    return text[start:text.index(b, start)]


class QmuxSession(unittest.TestCase):
    def test_retire_on_close_and_reset(self):
        src = (BRIDGE / 'coachz_baseband.cpp').read_text()
        board = BOARD.read_text()
        # Only hardware/IOKit operations are stubbed. The actual board selector,
        # close, poll, client lifetime and release callbacks execute below.
        code = r"""
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "coachz_bb_qmux.h"
#include "coachz_bb_control.h"
#include "coachz_bb_channels.h"
using IOReturn = int;
using OSAsyncReference64 = uint64_t[8];
struct IOMemoryDescriptor {};
struct IOExternalMethodDispatch {};
struct OSObject {};
struct IOExternalMethodArguments {
  uint32_t scalarInputCount, scalarOutputCount;
  uint64_t scalarInput[1], scalarOutput[4], structureInputSize, structureOutputSize;
};
enum { kIOReturnBadArgument = -1, kIOReturnAborted = -2 };
static bool locked;
static int lock;
static int *bb_lock = &lock;
static void IOLockLock(int *) { assert(!locked); locked = true; }
static void IOLockUnlock(int *) { assert(locked); locked = false; }
static void IOLockWakeup(int *, void *, bool) { assert(locked); }
static unsigned freed, aborted, deleted, sent;
static void IOFreeData(void *p, unsigned n) { assert(p && n); free(p); ++freed; }
""" + part(src, '#define BB_QUEUE ', '#define BB_SYNC_READ_SECONDS') + part(
            src, 'struct bb_frame {', '\n}\n\nstatic IOLock') + r"""
static cbq_bridge bb_qmux;
static cbc_state bb_control;
static bb_channel bb_ch[CBH_PUBLISHED];
static bb_tx bb_txq[BB_TX];
static uint32_t bb_tx_head, bb_tx_count, bb_pdp_owners[CBQ_MAX_CLIENTS];
static uint32_t bb_board_last_selector, bb_board_badargs;
static bool bb_act_known, bb_boot_image_sent;
static uint8_t bb_act_channel;
static void bb_finish_read(bb_read *r, int status, const uint8_t *data, uint32_t n) {
  assert(!locked && r->owner && status == kIOReturnAborted && !data && !n); ++aborted;
}
static void plj110q_del(uint32_t port) {
  auto &c = bb_qmux.client[port - CBQ_PORT_BASE];
  assert(!locked && !c.used && c.release_pending == 2 && !c.private_service);
  ++deleted;
}
static void bb_esim_step() { assert(locked); }
static void bb_pdp_poll() { assert(!locked); }
static void stub_send(uint32_t, uint32_t, uint32_t, const void *, uint32_t) { ++sent; }
static auto *bb_send = stub_send;
""" + part(board, 'static uint64_t plj110bb_release_count;', 'void plj110bb_thread(') + r"""
static auto *bb_del_client = plj110bb_del_client;
""" + part(src, 'static bb_frame bb_pop(', '// A QMI message for the modem') + part(
            src, 'static bool bb_is_qmux(', '// ----------------------------------') + part(
            src, 'extern "C" void coachz_baseband_poll(void)\n{',
            'extern "C" void coachz_baseband_report(') + r"""
struct User {
  uint32_t fChannel;
""" + part(src, '  void closeChannel()', '  IOReturn write(') + r"""
};
""" + part(src[src.index('class AppleBasebandUserClient :'):], '  IOReturn externalMethod(',
           '\n};').replace(' override', '') + r"""
static int control(unsigned selector, unsigned nin = 1, unsigned val = 0) {
  IOExternalMethodArguments a = {};
  a.scalarInputCount = nin; a.scalarInput[0] = val;
  return externalMethod(selector, &a, nullptr, nullptr, nullptr);
}
static void fill(unsigned channel, User *u) {
  auto &ch = bb_ch[channel];
  ch.owner = u; ch.frames[ch.head] = {1, (uint8_t *)malloc(1)}; ch.count = 1;
  ch.reads_waiting = BB_READS;
  for (auto &r : ch.reads) r.owner = u;
}
int main() {
  cbq_init(&bb_qmux); cbc_init(&bb_control);
  User a{CBH_QMUX1}, b{CBH_QMUX2}, other{CBH_QMUX1};
  fill(CBH_QMUX1, &a); fill(CBH_QMUX2, &b);
  auto &q1 = bb_ch[CBH_QMUX1]; auto &q2 = bb_ch[CBH_QMUX2];
  int x = cbq_client_alloc(&bb_qmux, 0, 1), y = cbq_client_alloc(&bb_qmux, 1, 1);
  int priv = cbq_client_alloc(&bb_qmux, 0, 0xe1), internal = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, 0xb);
  auto &c = bb_qmux.client[x];
  bb_pdp_owners[x] = bb_pdp_owners[y] = 1; bb_act_known = true; bb_act_channel = CBH_QMUX1;
  bb_txq[0] = {CBQ_PORT_BASE + (unsigned)x, 0, 0, 1, (uint8_t *)malloc(1), c.generation}; bb_tx_count = 1;
  uint64_t ticket = 0;
  assert(!bb_begin_io(CBH_QMUX1, &other, ticket));
  assert(bb_begin_io(CBH_QMUX1, &a, ticket));
  other.closeChannel();
  assert(!aborted && !freed && c.used && q1.owner == &a);
  a.closeChannel();
  assert(aborted == BB_READS && freed == 1 && !q1.owner && !q1.count && !q1.reads_waiting);
  assert(q2.count == 1 && q2.reads_waiting == BB_READS && q2.owner == &b);
  assert(!c.used && c.release_pending == 1 && !bb_qmux.client[priv].used);
  assert(!bb_qmux.client[priv].release_pending && bb_qmux.client[y].used);
  assert(!bb_act_known && !bb_pdp_owners[x] && bb_pdp_owners[y]);
  q1.owner = &a; // same object reopened; previous I/O is not transferable
  assert(!bb_current_io_locked(CBH_QMUX1, &a, ticket));
  assert(cbq_client_alloc(&bb_qmux, 0, 1) != x);
  coachz_baseband_poll();
  assert(deleted == 1 && !sent && freed == 2 && !c.release_pending);
  assert(cbq_client_alloc(&bb_qmux, 0, 1) == x && c.generation == 2);
  fill(CBH_QMUX1, &a);
  assert(bb_begin_io(CBH_QMUX1, &a, ticket));
  assert(control(CBC_RESET_MODEM, 0) == CBC_BAD_ARGUMENT);
  assert(control(CBC_POWER, 1, 1) == CBC_OK && c.used && q1.count && q2.count);
  assert(control(CBC_RESET_MODEM) == CBC_OK);
  assert(q1.owner == &a && q2.owner == &b && !bb_current_io_locked(CBH_QMUX1, &a, ticket));
  assert(!q1.count && !q2.count && freed == 4 && aborted == 3 * BB_READS);
  assert(control(CBC_POWERCYCLE) == CBC_OK); // no double release
  coachz_baseband_poll();
  assert(deleted == 4 && !sent && bb_qmux.client[internal].used);
  // Repeated storm: more releases than one poll batch; every cleanup must run.
  for (unsigned cycle = 0; cycle < 188; ++cycle) {
    for (unsigned i = 0; i < 44; ++i) assert(cbq_client_alloc(&bb_qmux, i % 2, 1) >= 0);
    assert(control(cycle ? CBC_RESET_MODEM : CBC_POWER) == CBC_OK);
    for (unsigned i = 0; i < 3; ++i) coachz_baseband_poll();
    assert(deleted == 4 + (cycle + 1) * 44 && bb_qmux.client[internal].used);
  }
  assert(!locked && plj110bb_release_count == 8276);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'session'
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror', '-I', str(BRIDGE),
                            '-x', 'c++', '-', '-o', str(output)], input=code, text=True, check=True)
            result = subprocess.run([str(output)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.count('PLJ110 BB: DEL_CLIENT port '), 18)
            self.assertIn('total 8192\n', result.stdout)


if __name__ == '__main__':
    unittest.main()
