/* Independently traced 20H392 arm64 capability callback/getter ABI. */
#ifndef PLJ110_CAPABILITIES16_H
#define PLJ110_CAPABILITIES16_H
#include <stdint.h>
#include <stddef.h>
struct plj110_cap16_hook {
    uint64_t va;
    uint32_t before[4];
    uintptr_t replacement;
};
typedef void (*plj110_cap16_features_fn)(uint32_t, const void *);
extern const struct plj110_cap16_hook plj110_cap16_hooks[];
extern const size_t plj110_cap16_hook_count;
void plj110_cap16_configure(intptr_t, plj110_cap16_features_fn, plj110_cap16_features_fn);
void plj110_cap16_reset(void);
void plj110_cap16_supported(uint32_t);
int plj110_cap16_supports(uint16_t);
void plj110_cap16_le_entry(uint32_t, const void *);
void plj110_cap16_local_entry(uint32_t, const void *);
void plj110_cap16_publish(uint32_t);
void plj110_cap16_prepare_advertising(void *);
#endif
