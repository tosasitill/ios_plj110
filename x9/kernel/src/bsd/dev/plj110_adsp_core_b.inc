/* MT6993 core B shares the board's AO/INFRA/TOP and AP resource ticket
 * with A. Only the administrator's paired operation can admit B. Each
 * core's transport keeps its own mailbox, queue and READY generation. */

static int
core_b_qualify(void)
{
    if (!core_b_admitted || !exclusive || !started || borrowed_ticket || ap_only)
        return ENXIO;
    return qualify();
}

static int
core_b_power_on(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    int error = core_b_state == CoreBDetached ? core_b_qualify() : EBUSY;
    if (!error)
        core_b_state = CoreBStopped;
    lck_mtx_unlock(&board_lock);
    return error;
}

static bool
core_b_power_held(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    bool held = core_b_state != CoreBDetached;
    lck_mtx_unlock(&board_lock);
    return held;
}

static int
core_b_validate(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    int error = core_b_state == CoreBDetached ? ENXIO : core_b_qualify();
    lck_mtx_unlock(&board_lock);
    return error;
}

static int
core_b_reset(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    begin_control();
    int error = core_b_state == CoreBDetached ? ENXIO : core_b_qualify();
    if (!error && core_b_wake_held)
        error = EBUSY;
    if (!error && core_b_state != CoreBStopped) {
        /* Only B is stopped. A remains running, so SYS_CLEAR and
         * RELOAD are invalid here, including during error recovery. */
        error = smc(SMC_STOP, 1);
        if (!error)
            core_b_state = CoreBStopped;
    }
    lck_mtx_unlock(&board_lock);
    return error;
}

static int
core_b_start(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    int error = core_b_state == CoreBStopped ? core_b_qualify() : EBUSY;
    if (!error) {
        /* An error return does not prove that the core stayed stopped. */
        core_b_state = CoreBStartIssued;
        error = smc(SMC_START, 1);
        if (!error)
            core_b_state = CoreBStarted;
    }
    lck_mtx_unlock(&board_lock);
    return error;
}

static int
core_b_power_off(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    int error = core_b_state == CoreBStopped && !core_b_wake_held ?
        core_b_qualify() : EBUSY;
    if (!error)
        core_b_state = CoreBDetached;
    lck_mtx_unlock(&board_lock);
    return error;
}

static int
core_b_wake_lock(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    int error = core_b_state == CoreBStarted && !core_b_wake_held ?
        core_b_qualify() : ENXIO;
    if (!error)
        core_b_wake_held = true;
    lck_mtx_unlock(&board_lock);
    return error;
}

static int
core_b_wake_unlock(void *context)
{
    (void)context;
    lck_mtx_lock(&board_lock);
    int error = core_b_wake_held ? 0 : EINVAL;
    core_b_wake_held = false;
    lck_mtx_unlock(&board_lock);
    return error;
}

/* Caller holds board_control_lock, with neither transport nor board locked. */
static int
control_dual(uint32_t op)
{
    if (!op) {
        int error = plj110_adsp_boot(0);
        if (error)
            return error;

        lck_mtx_lock(&board_lock);
        core_b_admitted = true; /* plj110_adsp_boot(A) observed a fresh READY */
        lck_mtx_unlock(&board_lock);
        error = plj110_adsp_boot(1);
        if (!error)
            return 0;

        /* The transport has already attempted B cleanup. Never replay a
         * failed B STOP here. Keep A's parent lease until explicit recovery. */
        lck_mtx_lock(&board_lock);
        bool retained = core_b_state != CoreBDetached;
        if (!retained)
            core_b_admitted = false;
        lck_mtx_unlock(&board_lock);
        int cleanup = retained ? EBUSY : plj110_adsp_shutdown(0);
        printf("PLJ110 ADSP: core B boot errno=%d, A cleanup errno=%d, B lease held=%d\n",
            error, cleanup, retained);
        return error;
    }

    int error = plj110_adsp_shutdown(1);
    if (error)
        return error;

    lck_mtx_lock(&board_lock);
    if (core_b_state != CoreBDetached) {
        lck_mtx_unlock(&board_lock);
        return EBUSY;
    }
    core_b_admitted = false;
    new_control = true; /* B may have consumed the explicit recovery token */
    lck_mtx_unlock(&board_lock);
    return plj110_adsp_shutdown(0);
}
