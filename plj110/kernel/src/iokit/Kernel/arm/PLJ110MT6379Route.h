#ifndef PLJ110_MT6379_ROUTE_H
#define PLJ110_MT6379_ROUTE_H
#include <stdint.h>

// This boot's PLJ110 topology, not an IRQ, SPMI or power grant.
#define PLJ110_MT6379_ROUTE_KEY "plj110-mt6379-route"
#define PLJ110_MT6379_ROUTE_BYTES 48u
struct PLJ110MT6379Route {
    uint32_t spi, spiType, instance, bankBase, local, gpio, gpioType, mfd;
};
struct PLJ110MT6379Topology {
    uint32_t version, gicd, pmifP, sid;
    struct PLJ110MT6379Route irq;
};
static inline int plj110_mt6379_route_valid(const struct PLJ110MT6379Route *r)
{
    return r && r->spi == 414 && r->spiType == 4 && r->instance == 2 &&
        r->bankBase == 0x13080000 && r->local == 28 && r->gpio == 61 &&
        r->gpioType == 8 && r->mfd == 120;
}
static inline int plj110_mt6379_topology_valid(const struct PLJ110MT6379Topology *t)
{
    return t && t->version == 1 && t->gicd == 0x06800000 && t->pmifP == 0x1c018000 &&
        t->sid == 14 && plj110_mt6379_route_valid(&t->irq);
}
// Optional companion topology in the same validated LK boot tree.
// GPIO interrupts are still subject to the separate runtime one-shot check.
#define PLJ110_SC8547D_ROUTE_KEY "plj110-sc8547d-route"
#define PLJ110_SC8547D_ROUTE_BYTES 32u
struct PLJ110SC8547DTopology {
    uint32_t version, mainBus, slaveBus, hz, address, mainGPIO, slaveGPIO, functions;
};
static inline int plj110_sc8547d_topology_valid(const struct PLJ110SC8547DTopology *t)
{
    return t && t->version == 1 && t->mainBus == 0x13950000 && t->slaveBus == 0x12970000 &&
        t->hz == 400000 && t->address == 0x6a && t->mainGPIO == 38 && t->slaveGPIO == 37 &&
        t->functions == 7; // main VOOC, main UFCS, slave CP
}
#endif
