/* Read-only decmpfs zlib format parser. No vnode, allocation or media writes.
 * Format: BE resource envelope, length-prefixed LE block table, 64KiB units.
 * Independent implementation; bounded against supplied resource/file sizes.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#define PLJ110DC_BLOCK 65536U
#define PLJ110DC_INPUT (PLJ110DC_BLOCK+1U)
enum {PLJ110DC_FORMAT=-1,PLJ110DC_IO=-2,PLJ110DC_INFLATE=-3,PLJ110DC_RANGE=-4};
struct plj110dc_io {
 void *context;
 uint64_t resource_size;
 int (*read)(void *,uint64_t,void *,size_t);
 /* Must reach a valid zlib stream end and produce exactly expected bytes.
  * Actual Apple type4 entries include non-stream tail bytes: table bounds,
  * not zlib total_in, determine the next block. Never decode tails as data. */
 int (*inflate)(void *,const uint8_t *,size_t,uint8_t *,size_t);
};
struct plj110dc_resource {uint64_t base,length,file_size;uint32_t blocks;};
struct plj110dc_workspace {uint8_t input[PLJ110DC_INPUT],output[PLJ110DC_BLOCK];};
int plj110dc_open(const struct plj110dc_io *,uint64_t,struct plj110dc_resource *);
int plj110dc_read(const struct plj110dc_io *,const struct plj110dc_resource *,uint64_t,void *,size_t,struct plj110dc_workspace *);
int plj110dc_decode(const struct plj110dc_io *,const uint8_t *,size_t,uint8_t *,size_t);
