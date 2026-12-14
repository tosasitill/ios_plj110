#ifndef X9_MT6379_ROUTE_H
#define X9_MT6379_ROUTE_H
#include <stdint.h>

// This boot's PLJ110 topology, not an IRQ, SPMI or power grant.
#define X9_MT6379_ROUTE_KEY "x9-mt6379-route"
#define X9_MT6379_ROUTE_BYTES 48u
struct X9MT6379Route {
    uint32_t spi, spiType, instance, bankBase, local, gpio, gpioType, mfd;
};
struct X9MT6379Topology {
    uint32_t version, gicd, pmifP, sid;
    struct X9MT6379Route irq;
};
static inline int x9_mt6379_route_valid(const struct X9MT6379Route *r)
{
    return r && r->spi == 414 && r->spiType == 4 && r->instance == 2 &&
        r->bankBase == 0x13080000 && r->local == 28 && r->gpio == 61 &&
        r->gpioType == 8 && r->mfd == 120;
}
static inline int x9_mt6379_topology_valid(const struct X9MT6379Topology *t)
{
    return t && t->version == 1 && t->gicd == 0x06800000 && t->pmifP == 0x1c018000 &&
        t->sid == 14 && x9_mt6379_route_valid(&t->irq);
}
#endif
