/* RAW10 v2 header arithmetic only. No device, image payload, or capture. */
#include "test_frame_header.h"
#include <assert.h>
#include <stdio.h>

static void check(const struct mode *m)
{
    struct hakios_camera_frame peek = test_frame_header(m);
    assert(plj110_camera_valid_frame(&peek, m->sensor));
    size_t bytes = sizeof(peek) + (size_t)peek.stride * peek.height;
    struct hakios_camera_frame f = peek;
#define ACCEPT(seq, sof, done) plj110_camera_valid_packet(&f, &peek, m->sensor, bytes, seq, sof, done)
    /* A non-consuming peek may be read back exactly. After a lens change,
     * sequence numbering restarts but the last output clocks still apply. */
    assert(ACCEPT(0, 0, 0));
    assert(ACCEPT(0, 99, 109));
    assert(!ACCEPT(0, 100, 109));
    assert(!ACCEPT(0, 99, 110));
    assert(!ACCEPT(7, 0, 0));
    assert(!plj110_camera_valid_packet(&f, &peek, m->sensor, bytes - 1, 0, 0, 0));
    f.sequence = 6;
    assert(!ACCEPT(0, 0, 0));
    f = peek; f.time++;
    assert(!ACCEPT(0, 0, 0));
    f = peek; f.sof_time_lo++;
    assert(!ACCEPT(0, 0, 0));
    f = peek; f.gain++;
    assert(!ACCEPT(0, 0, 0));
    /* A writer may advance while the reader allocates a buffer. Gaps are
     * legal, but neither SOF nor DONE may repeat or move backwards. */
    f = peek; f.sequence = 10; f.time = 130;
    assert(!ACCEPT(0, 0, 0));
    f.sof_time_lo = 105; f.time = 109;
    assert(!ACCEPT(0, 0, 0));
    f.sof_time_lo = 120; f.time = 130;
    assert(ACCEPT(0, 0, 0));
    assert(ACCEPT(9, 119, 129));
    assert(!ACCEPT(10, 119, 129));
    assert(!ACCEPT(9, 120, 129));
    assert(!ACCEPT(9, 119, 130));
    f.reserved[0] = 1;
    assert(!ACCEPT(0, 0, 0));
#undef ACCEPT
}

int main(void)
{
    for (size_t i=0; i<sizeof(modes)/sizeof(modes[0]); i++) check(&modes[i]);
    puts("RAW10 v2: four profile header, peek and continuity checks passed (host only)");
    return 0;
}
