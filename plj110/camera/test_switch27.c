#include <assert.h>
#include <stdio.h>
#include "switch27.h"

static struct plj110_switch27 at(float from, float to, float zoom,
                                 double candidate_ms, double since_ms, int last)
{
    return (struct plj110_switch27){from, to, zoom, candidate_ms, since_ms, last};
}

int main(void)
{
    /* Preset taps are decisive: no stability or dwell wait, either way. */
    struct plj110_switch27 s = at(1, 3, 3, 0, 0, 0);
    assert(!plj110_switch27_decisive(&s)); /* exactly on the anchor */
    s = at(1, 3, 3.6f, 0, 0, -1);
    assert(plj110_switch27_decisive(&s) && plj110_switch27_ready(&s));
    s = at(3, 1, 1, 0, 0, 1); /* tap 1x from telephoto */
    assert(plj110_switch27_decisive(&s) && plj110_switch27_ready(&s));
    s = at(1, 0.6f, 0.6f, 0, 0, 1); /* tap 0.6x from wide */
    assert(plj110_switch27_decisive(&s) && plj110_switch27_ready(&s));
    s = at(0.6f, 1, 1, 0, 0, -1); /* tap 1x from ultrawide: on anchor */
    assert(!plj110_switch27_decisive(&s) && !plj110_switch27_ready(&s));
    s = at(0.6f, 1, 1.2f, 0, 0, -1);
    assert(plj110_switch27_decisive(&s) && plj110_switch27_ready(&s));

    /* Pinch jitter just past an anchor keeps the old anti-flap waits. */
    s = at(1, 3, 3.05f, 119, 10000, 0);
    assert(!plj110_switch27_ready(&s));
    s = at(1, 3, 3.05f, 120, 449, -1); /* reversal dwell still applies */
    assert(!plj110_switch27_ready(&s));
    s = at(1, 3, 3.05f, 120, 450, -1);
    assert(plj110_switch27_ready(&s));
    s = at(1, 0.6f, 0.95f, 120, 100, 1);
    assert(!plj110_switch27_ready(&s));

    /* One pinch sweeping 0.6 -> 1 -> 3: second leg needs no dwell. */
    s = at(1, 3, 3.05f, 120, 50, 1);
    assert(plj110_switch27_ready(&s));
    s = at(1, 0.6f, 0.95f, 120, 50, -1);
    assert(plj110_switch27_ready(&s));

    /* Degenerate input never switches. */
    s = at(1, 1, 2, 10000, 10000, 0);
    assert(!plj110_switch27_ready(&s));
    assert(!plj110_switch27_ready(NULL));
    s = at(1, 3, NAN, 10000, 10000, 0);
    assert(!plj110_switch27_decisive(&s));
    puts("switch27 policy ok");
    return 0;
}
