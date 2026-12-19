#ifndef PLJ110_MT6993_EINT_LAYOUT_H
#define PLJ110_MT6993_EINT_LAYOUT_H
#include <stdint.h>

/* A compact inverse of the five live mediatek,pins banks, never an owner. */
#define PLJ110_EINT_KEY "plj110-mt6993-eint"
#define PLJ110_EINT_BYTES 464u
#define PLJ110_EINT_BANKS 5u
#define PLJ110_EINT_LINES 213u
#define PLJ110_EINT_DEBOUNCE 0x8000u
struct PLJ110EINTLayout {
    uint32_t version, gicd, spi, spiType, base[PLJ110_EINT_BANKS];
    uint16_t pin[PLJ110_EINT_LINES], reserved;
};
static inline unsigned plj110_eint_first(unsigned bank)
{
    const uint16_t first[]={0,82,118,156,189,213};
    return bank<=PLJ110_EINT_BANKS ? first[bank] : PLJ110_EINT_LINES;
}
static inline unsigned plj110_eint_count(unsigned bank)
{ return bank<PLJ110_EINT_BANKS ? plj110_eint_first(bank+1)-plj110_eint_first(bank) : 0; }
static inline int plj110_eint_layout_valid(const struct PLJ110EINTLayout *d)
{
    const uint32_t bases[]={0x12080000,0x12880000,0x13080000,0x13850000,0x1c54a000};
    if(!d || d->version!=1 || d->gicd!=0x6800000 || d->spi!=414 || d->spiType!=4 ||
       d->reserved || d->pin[28]!=37 || d->pin[29]!=38 || d->pin[118+28]!=61)return 0;
    for(unsigned b=0;b<PLJ110_EINT_BANKS;b++)if(d->base[b]!=bases[b])return 0;
    uint32_t ids[9]={0};
    for(unsigned i=0;i<PLJ110_EINT_LINES;i++) {
        unsigned id=d->pin[i]&~PLJ110_EINT_DEBOUNCE;
        uint32_t bit=1u<<(id%32);
        if(id>=276 || (ids[id/32]&bit))return 0;
        ids[id/32]|=bit;
    }
    return 1;
}
#endif
