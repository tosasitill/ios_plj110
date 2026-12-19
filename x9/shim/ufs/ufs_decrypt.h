#pragma once
#include <stddef.h>
#include <stdint.h>
#include "crypto/aes.h"
#define PLJ110D_KEY_UNAVAILABLE (-60)
#define PLJ110D_ARGUMENT (-61)
#define PLJ110D_UNSUPPORTED (-62)
/* Only 4096-byte AES-256-XTS data units; no writes, HKDF/master-key handling,
 * hardware-wrapped keys or CTS. Key is effective 64-byte XTS key K1||K2. */
struct plj110d_xts {struct AES_ctx data,tweak;unsigned ready;};
struct plj110d_context {struct plj110d_xts metadata,file;uint64_t metadata_iv_sector;};
int plj110d_xts_init(struct plj110d_xts *,const uint8_t *key,size_t);
int plj110d_xts_decrypt(struct plj110d_xts *,uint64_t dun,void *data,size_t);
int plj110d_init(struct plj110d_context *,const uint8_t *metadata_key,const uint8_t *file_effective_key,uint64_t iv_sector);
int plj110d_metadata(struct plj110d_context *,uint64_t partition_block,void *);
/* Android v2 AES-256-XTS + IV_INO_LBLK_64: low32 logical block, high32 ino.
 * Contents bio bypasses dm-default-key: never apply metadata key here. */
int plj110d_file(struct plj110d_context *,uint32_t inode,uint64_t logical_block,void *);
void plj110d_clear(struct plj110d_context *);
