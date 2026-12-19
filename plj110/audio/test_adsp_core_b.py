"""Host exercise of the core B board callbacks and dual-core coordinator."""
import pathlib
import subprocess
import tempfile
import unittest


DEV = pathlib.Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
SOURCE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <stdio.h>

enum { CoreBDetached, CoreBStopped, CoreBStartIssued, CoreBStarted };
static int core_b_state, board_lock;
static bool core_b_admitted, exclusive, started, ap_only, core_b_wake_held;
static bool new_control, borrowed_ticket;
static int start_error, stop_error, a_ready_error, b_ready_error;
enum { A_BOOT = 1, B_BOOT, A_STOP, B_STOP, SMC_START, SMC_STOP };
static unsigned event_count, events[16];

static void remember(unsigned event)
{
    assert(event_count < sizeof(events) / sizeof(events[0]));
    events[event_count++] = event;
}

static void lck_mtx_lock(int *lock) { assert(!*lock); *lock = 1; }
static void lck_mtx_unlock(int *lock) { assert(*lock); *lock = 0; }
static int qualify(void) { assert(board_lock); return 0; }
static void begin_control(void) { assert(board_lock); new_control = false; }
static int smc(uint32_t op, uint32_t core)
{
    assert(board_lock && core == 1 && started && core_b_admitted);
    assert(op == SMC_START || op == SMC_STOP);
    if (op == SMC_START)
        assert(core_b_state == CoreBStartIssued);
    remember(op);
    return op == SMC_START ? start_error : stop_error;
}
static int plj110_adsp_boot(uint32_t core);
static int plj110_adsp_shutdown(uint32_t core);
#include "plj110_adsp_core_b.inc"

static int plj110_adsp_boot(uint32_t core)
{
    assert(!board_lock && core < 2);
    remember(core ? B_BOOT : A_BOOT);
    if (!core) {
        assert(!core_b_admitted);
        exclusive = started = a_ready_error == 0;
        return a_ready_error;
    }
    int error = core_b_power_on(NULL);
    if (!error) error = core_b_reset(NULL);
    if (!error) error = core_b_start(NULL);
    if (!error) error = b_ready_error;
    if (error && core_b_power_held(NULL) && !core_b_reset(NULL))
        assert(!core_b_power_off(NULL));
    return error;
}

static int plj110_adsp_shutdown(uint32_t core)
{
    assert(!board_lock && core < 2);
    remember(core ? B_STOP : A_STOP);
    if (!core) {
        assert(core_b_state == CoreBDetached && !core_b_admitted);
        exclusive = started = false;
        return 0;
    }
    if (!core_b_power_held(NULL))
        return 0;
    int error = core_b_reset(NULL);
    return error ? error : core_b_power_off(NULL);
}

int main(void)
{
    assert(core_b_power_on(NULL) == ENXIO);
    assert(core_b_validate(NULL) == ENXIO);
    a_ready_error = ETIMEDOUT;
    assert(control_dual(0) == ETIMEDOUT);
    assert(event_count == 1 && events[0] == A_BOOT);
    a_ready_error = 0;
    event_count = 0;

    assert(control_dual(0) == 0);
    assert(event_count == 3 && events[0] == A_BOOT &&
        events[1] == B_BOOT && events[2] == SMC_START);
    assert(core_b_state == CoreBStarted && core_b_validate(NULL) == 0);
    assert(core_b_power_off(NULL) == EBUSY);
    assert(!core_b_wake_lock(NULL));
    assert(core_b_reset(NULL) == EBUSY);
    assert(!core_b_wake_unlock(NULL));
    assert(!control_dual(1));
    assert(event_count == 6 && events[3] == B_STOP &&
        events[4] == SMC_STOP && events[5] == A_STOP);

    start_error = EIO;
    stop_error = EIO;
    event_count = 0;
    assert(control_dual(0) == EIO);
    assert(event_count == 4 && events[3] == SMC_STOP);
    assert(core_b_state == CoreBStartIssued && core_b_admitted && started);
    assert(control_dual(1) == EIO);
    assert(event_count == 6 && events[5] == SMC_STOP && started);
    stop_error = 0;
    assert(!control_dual(1));
    assert(event_count == 9 && events[8] == A_STOP);

    start_error = 0;
    b_ready_error = ETIMEDOUT;
    event_count = 0;
    assert(control_dual(0) == ETIMEDOUT);
    assert(event_count == 5 && events[2] == SMC_START &&
        events[3] == SMC_STOP && events[4] == A_STOP);
    assert(core_b_state == CoreBDetached && !core_b_admitted && !started);
}
'''


class CoreBLifecycleTests(unittest.TestCase):
    def test_dual_core_lifecycle(self):
        with tempfile.TemporaryDirectory() as temp:
            source = pathlib.Path(temp) / 'core_b.c'
            executable = pathlib.Path(temp) / 'core_b'
            source.write_text(SOURCE)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(DEV), str(source), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    unittest.main()
