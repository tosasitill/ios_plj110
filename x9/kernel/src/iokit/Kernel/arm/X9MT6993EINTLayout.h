#ifndef X9_MT6993_EINT_LAYOUT_H
#define X9_MT6993_EINT_LAYOUT_H
#include <stdint.h>

/* A compact inverse of the five live mediatek,pins banks, never an owner. */
#define X9_EINT_KEY "x9-mt6993-eint"
#define X9_EINT_BYTES 464u
#define X9_EINT_BANKS 5u
#define X9_EINT_LINES 213u
#define X9_EINT_DEBOUNCE 0x8000u
struct X9EINTLayout {
    uint32_t version, gicd, spi, spiType, base[X9_EINT_BANKS];
    uint16_t pin[X9_EINT_LINES], reserved;
};
static inline unsigned x9_eint_first(unsigned bank)
{
    const uint16_t first[]={0,82,118,156,189,213};
    return bank<=X9_EINT_BANKS ? first[bank] : X9_EINT_LINES;
}
static inline unsigned x9_eint_count(unsigned bank)
{ return bank<X9_EINT_BANKS ? x9_eint_first(bank+1)-x9_eint_first(bank) : 0; }
static inline int x9_eint_layout_valid(const struct X9EINTLayout *d)
{
    const uint32_t bases[]={0x12080000,0x12880000,0x13080000,0x13850000,0x1c54a000};
    if(!d || d->version!=1 || d->gicd!=0x6800000 || d->spi!=414 || d->spiType!=4 ||
       d->reserved || d->pin[28]!=37 || d->pin[29]!=38 || d->pin[118+28]!=61)return 0;
    for(unsigned b=0;b<X9_EINT_BANKS;b++)if(d->base[b]!=bases[b])return 0;
    uint32_t ids[9]={0};
    for(unsigned i=0;i<X9_EINT_LINES;i++) {
        unsigned id=d->pin[i]&~X9_EINT_DEBOUNCE;
        uint32_t bit=1u<<(id%32);
        if(id>=276 || (ids[id/32]&bit))return 0;
        ids[id/32]|=bit;
    }
    return 1;
}
#endif
