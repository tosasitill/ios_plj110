#pragma once
#include "zlib_resource.h"
#define PLJ110D_CODEC_SCRATCH 65536U
struct plj110d_resource {struct plj110dc_resource zlib;uint64_t size,bytes;uint32_t blocks,type;};
struct plj110d_workspace {struct plj110dc_workspace data;uint64_t aligned;uint8_t codec[PLJ110D_CODEC_SCRATCH];};
int plj110d_supported(unsigned);
int plj110d_inline(unsigned);
int plj110d_codec_decode(unsigned,const uint8_t *,size_t,uint8_t *,size_t,void *);
int plj110d_decode(const struct plj110dc_io *,unsigned,const uint8_t *,size_t,uint8_t *,size_t,void *);
int plj110d_open(const struct plj110dc_io *,unsigned,uint64_t,struct plj110d_resource *);
int plj110d_read(const struct plj110dc_io *,const struct plj110d_resource *,uint64_t,void *,size_t,struct plj110d_workspace *);
