// SPDX-License-Identifier: MIT
// Synthetic RAW10 and control receipts; never use actual hardware.
#pragma once
#if !TARGET_OS_OSX || defined(NDEBUG)
#error macOS test only
#endif
enum { Status = 51, Stream = 52, Torch = 53, Observer = 54 };
static struct {
    bool open, observing, badOn, badOff, changedChannel, changedLimit;
    int statusError;
    uint32_t request, closes, writes;
} lamp;
static struct {
    bool statusOpen, streamOpen;
    uint32_t sensor, retired, reads, stops, closes, tick;
    uint32_t starts, peeks, peekTimeouts, interruptPeek;
    unsigned statusOpens, statusCloses, capacityChecks, failCapacity;
    unsigned fullAttempts, streamChecks;
    int statusCloseError, streamCheckError;
    uint64_t generation;
    bool advanceOnTimeout, advanceOnPeek, faultOnTimeout, dualOnly;
    int readError, statusError;
    struct hakios_camera_frame head;
    const uint8_t *fixture;
    size_t fixtureBytes;
} source;

static int test_open(const char *path, int flags)
{
    if (!strcmp(path, PLJ110_TORCH_DEVICE)) {
        if (flags == (O_RDONLY | O_CLOEXEC)) {
            assert(!lamp.observing && !lamp.open);
            lamp.observing = true;
            return Observer;
        }
        assert(!lamp.open && flags == (O_WRONLY | O_CLOEXEC));
        lamp.open = true;
        return Torch;
    }
    if (!strcmp(path, PLJ110_CAMERA_STATUS_DEVICE)) {
        assert(!source.statusOpen && flags == (O_RDONLY | O_CLOEXEC));
        if (source.statusError) { errno = source.statusError; return -1; }
        ++source.statusOpens;
        source.statusOpen = true;
        return Status;
    }
    assert(!strcmp(path, PLJ110_CAMERA_DEVICE) && !source.streamOpen && flags == (O_RDWR | O_CLOEXEC));
    source.streamOpen = true;
    return Stream;
}

static int test_close(int fd)
{
    if (fd == Observer) {
        assert(lamp.observing);
        lamp.observing = false;
    } else if (fd == Torch) {
        assert(lamp.open && lamp.request == 0);
        lamp.open = false;
        lamp.closes++;
    } else if (fd == Status) {
        assert(source.statusOpen);
        source.statusOpen = false;
        ++source.statusCloses;
        if (source.statusCloseError) { errno = source.statusCloseError; return -1; }
    } else {
        assert(fd == Stream && source.streamOpen);
        source.streamOpen = false;
        source.closes++;
    }
    return 0;
}

static int test_ioctl(int fd, unsigned long request, void *data)
{
    if (fd == Torch || fd == Observer) {
        assert((fd == Torch ? lamp.open : lamp.observing) && request == PLJ110_TORCH_GET_STATUS);
        if (lamp.statusError) { errno = lamp.statusError; return -1; }
        struct plj110_torch_status st = {.version=1,.mode=3,.channel=1,.flags=PLJ110_TORCH_READY,
                                     .max_current_ua=100000,.max_seconds=15,.device_info=0x75};
        if (lamp.request) {
            assert(lamp.request == 537 || lamp.request == 1);
            st.enable = lamp.badOn ? 0x14 : 0x12;
            st.current_ua = lamp.request == 537 ? 50000 : 25000;
            st.level = st.current_ua / 100;
        } else if (lamp.badOff) st.flags |= PLJ110_TORCH_OFF_FAILED;
        if (lamp.changedChannel) st.channel = 2;
        if (lamp.changedLimit) st.max_seconds = 10;
        *(struct plj110_torch_status *)data = st;
        return 0;
    }
    assert(fd == Status ? source.statusOpen : fd == Stream && source.streamOpen);
    uint32_t mask = source.dualOnly ? PLJ110_CAMERA_DUAL_MASK : PLJ110_CAMERA_ALL_MASK;
    uint32_t live = PLJ110_CAMERA_READY | PLJ110_CAMERA_PROBED;
    uint32_t state = live | (source.sensor ? PLJ110_CAMERA_STREAMING : 0);
    if (source.faultOnTimeout && source.peeks) state |= PLJ110_CAMERA_FAULT;
    switch (request) {
    case PLJ110_CAMERA_GET_STATUS:
        if (fd == Stream) {
            ++source.streamChecks;
            if (source.streamCheckError) { errno = source.streamCheckError; return -1; }
        }
        *(struct plj110_camera_status *)data = (struct plj110_camera_status){
            .version=1, .mode=2, .flags=state, .sensor=source.sensor,
            .supported_mask=mask, .generation=source.generation, .chip_id={0x9186,0x0615}};
        break;
    case PLJ110_CAMERA_GET_LENSES:
        assert(fd == Status);
        *(struct plj110_camera_lenses *)data = (struct plj110_camera_lenses){
            1,4,mask,0,{{1,0x9186,live,0},{2,0x0615,live,0},
                        {3,source.dualOnly?0:0x38e5,source.dualOnly?0:live,0},
                        {4,source.dualOnly?0:0x8202,source.dualOnly?0:live,0}}};
        break;
    case PLJ110_CAMERA_GET_SWITCH_CAPACITY:
        assert(fd == Status && source.retired <= 7);
        if (++source.capacityChecks == source.failCapacity) { errno = EIO; return -1; }
        *(struct plj110_camera_switch_capacity *)data = (struct plj110_camera_switch_capacity){
            1,PLJ110_CAMERA_SWITCH_SERIAL,8,source.retired,7-source.retired,{0}};
        break;
    case PLJ110_CAMERA_STOP: {
        struct plj110_camera_stop *r = data;
        assert(fd == Stream && source.sensor && r->sensor == source.sensor);
        assert(r->version == 1 && r->generation_before == source.generation);
        r->generation_after = ++source.generation;
        r->state_before = state;
        r->state_after = state & ~PLJ110_CAMERA_STREAMING;
        r->owned_before = PLJ110_CAM_STOP_POWER | PLJ110_CAM_STOP_CAPTURE | PLJ110_CAM_STOP_STREAM;
        r->flags = PLJ110_CAM_STOP_RETIRED;
        source.stops++;
        source.sensor = 0;
        break;
    }
    default: abort();
    }
    return 0;
}

static ssize_t test_write(int fd, const void *bytes, size_t n)
{
    if (fd == Torch) {
        assert(lamp.open && n == sizeof(lamp.request));
        memcpy(&lamp.request,bytes,n);
        lamp.writes++;
        return n;
    }
    const struct hakios_camera_command *cmd = bytes;
    assert(fd == Stream && source.streamOpen && n == sizeof(*cmd));
    assert(cmd->command == HAKIOS_CAMERA_SENSOR && cmd->b == ~0u && plj110_camera_sensor_valid(cmd->a));
    if (source.sensor) source.retired++;
    source.starts++;
    source.generation++;
    source.sensor = cmd->a;
    source.head = test_frame_header(&modes[source.sensor-1]);
    source.head.sof_time_lo += source.tick;
    source.head.time += source.tick;
    return n;
}

static ssize_t test_read(int fd, void *bytes, size_t n)
{
    assert(fd == Stream && source.streamOpen && source.sensor);
    struct hakios_camera_frame *f = &source.head;
    if (n == sizeof(*f)) {
        source.peeks++;
        bool interrupted = source.peeks == source.interruptPeek;
        if (interrupted || source.peekTimeouts) {
            if (!interrupted) source.peekTimeouts--;
            if (source.advanceOnTimeout) source.generation++;
            errno = interrupted ? EINTR : EAGAIN;
            return -1;
        }
    } else {
        ++source.fullAttempts;
        if (source.advanceOnTimeout && (source.readError == EAGAIN || source.readError == EINTR))
            ++source.generation;
    }
    if (source.readError) { errno = source.readError; return -1; }
    memcpy(bytes, f, sizeof(*f));
    if (n == sizeof(*f)) {
        if (source.advanceOnPeek) source.generation++;
        return n; // Non-consuming peek.
    }
    size_t half = (size_t)f->height * f->stride / 2;
    assert(n == sizeof(*f) + 2*half);
    uint8_t *raw = (uint8_t *)bytes + sizeof(*f);
    if (source.fixture) {
        assert(source.fixtureBytes == 2 * half);
        memcpy(raw, source.fixture, 2 * half);
    } else {
        memset(raw, 24, half);
        memset(raw + half, 180, half);
    }
    source.reads++;
    source.tick += 100000;
    f->sof_time_lo += 100000;
    f->time += 100000;
    f->sequence++;
    return n;
}
