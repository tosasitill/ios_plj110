/* Read-only decmpfs types 3/4 and 7-14. Legacy zlib envelope and modern
 * little-endian contiguous offset tables are deliberately parsed separately. */
#include "all_resource.h"
static uint32_t le32(const uint8_t *p)
{return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static void copy(void *d,const void *s,size_t n)
{uint8_t *a=d;const uint8_t *b=s;while(n--)*a++=*b++;}
static int read_at(const struct plj110dc_io *io,uint64_t offset,void *out,size_t n)
{
 if(!io||!io->read||offset>io->resource_size||n>io->resource_size-offset)return PLJ110DC_FORMAT;
 return io->read(io->context,offset,out,n)?PLJ110DC_IO:0;
}
int plj110d_supported(unsigned type)
{return type==3||type==4||(type>=7&&type<=14);}
int plj110d_inline(unsigned type)
{return plj110d_supported(type)&&(type&1);}
int plj110d_decode(const struct plj110dc_io *io,unsigned type,const uint8_t *src,size_t n,uint8_t *dst,size_t expected,void *scratch)
{
 if(!plj110d_supported(type)||!src||!dst||!n||n>PLJ110DC_INPUT||expected>PLJ110DC_BLOCK)return PLJ110DC_FORMAT;
 if(type==3||type==4)return plj110dc_decode(io,src,n,dst,expected);
 int raw=type==9||type==10;
 if(type==9&&src[0]!=0xcc)return PLJ110DC_FORMAT;
 if((type==7||type==8)&&src[0]==6)raw=1;
 if((type==13||type==14)&&src[0]==0xff)raw=1;
 if(raw) {
  if(n-1!=expected)return PLJ110DC_FORMAT;
  copy(dst,src+1,expected);return 0;
 }
 return plj110d_codec_decode(type,src,n,dst,expected,scratch);
}
int plj110d_open(const struct plj110dc_io *io,unsigned type,uint64_t bytes,struct plj110d_resource *r)
{
 if(!io||!r||!plj110d_supported(type)||plj110d_inline(type)||!bytes||bytes>(64ULL<<30))return PLJ110DC_FORMAT;
 *r=(struct plj110d_resource){.size=io->resource_size,.bytes=bytes,.type=type};
 if(type==4)return plj110dc_open(io,bytes,&r->zlib);
 uint64_t blocks=(bytes+PLJ110DC_BLOCK-1)/PLJ110DC_BLOCK,table=(blocks+1)*4;
 if(table>UINT32_MAX||io->resource_size>UINT32_MAX||table>io->resource_size)return PLJ110DC_FORMAT;
 uint8_t first[4],last[4];int e=read_at(io,0,first,4);if(e)return e;
 e=read_at(io,blocks*4,last,4);if(e)return e;
 if(le32(first)!=table||le32(last)!=io->resource_size)return PLJ110DC_FORMAT;
 r->blocks=(uint32_t)blocks;return 0;
}
int plj110d_read(const struct plj110dc_io *io,const struct plj110d_resource *r,uint64_t offset,void *destination,size_t length,struct plj110d_workspace *w)
{
 if(!io||!r||!w||(!destination&&length)||offset>r->bytes||length>r->bytes-offset||r->size!=io->resource_size)return PLJ110DC_RANGE;
 if(r->type==4)return plj110dc_read(io,&r->zlib,offset,destination,length,&w->data);
 if(!plj110d_supported(r->type)||plj110d_inline(r->type)||!r->blocks)return PLJ110DC_FORMAT;
 uint8_t *dst=destination;
 while(length) {
  uint32_t index=(uint32_t)(offset/PLJ110DC_BLOCK);uint8_t pair[8];
  if(index>=r->blocks)return PLJ110DC_RANGE;
  int e=read_at(io,(uint64_t)index*4,pair,sizeof(pair));if(e)return e;
  uint32_t start=le32(pair),end=le32(pair+4);uint64_t table=((uint64_t)r->blocks+1)*4;
  if(start<table||end<=start||end>r->size||end-start>PLJ110DC_INPUT)return PLJ110DC_FORMAT;
  uint64_t base=(uint64_t)index*PLJ110DC_BLOCK;size_t expected=(size_t)(r->bytes-base);
  if(expected>PLJ110DC_BLOCK)expected=PLJ110DC_BLOCK;
  e=read_at(io,start,w->data.input,end-start);if(e)return e;
  e=plj110d_decode(io,r->type,w->data.input,end-start,w->data.output,expected,w->codec);if(e)return e;
  size_t skip=(size_t)(offset%PLJ110DC_BLOCK),take=expected-skip;if(take>length)take=length;
  copy(dst,w->data.output+skip,take);dst+=take;offset+=take;length-=take;
 }
 return 0;
}
