#include "zlib_resource.h"
static uint32_t le32(const uint8_t *p)
{return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static uint32_t be32(const uint8_t *p)
{return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];}
static void copy(void *d,const void *s,size_t n)
{uint8_t *a=d;const uint8_t *b=s;while(n--)*a++=*b++;}
static int read_at(const struct plj110dc_io *io,uint64_t offset,void *out,size_t size)
{
 if(offset>io->resource_size||size>io->resource_size-offset)return PLJ110DC_FORMAT;
 return io->read(io->context,offset,out,size)?PLJ110DC_IO:0;
}
int plj110dc_decode(const struct plj110dc_io *io,const uint8_t *input,size_t length,uint8_t *out,size_t expected)
{
 if(!io||!io->inflate||!input||!out||!length||length>PLJ110DC_INPUT||!expected||expected>PLJ110DC_BLOCK)return PLJ110DC_FORMAT;
 if((input[0]&15)==15) {
  if(length-1!=expected)return PLJ110DC_FORMAT;
  copy(out,input+1,expected);return 0;
 }
 if(length<2||input[0]!=0x78||(((unsigned)input[0]<<8|input[1])%31)||input[1]&0x20)return PLJ110DC_FORMAT;
 return io->inflate(io->context,input,length,out,expected)?PLJ110DC_INFLATE:0;
}
int plj110dc_open(const struct plj110dc_io *io,uint64_t bytes,struct plj110dc_resource *out)
{
 if(!io||!io->read||!io->inflate||!out||!bytes||bytes>(64ULL<<30))return PLJ110DC_FORMAT;
 uint8_t header[16],prefix[8];int error=read_at(io,0,header,sizeof(header));if(error)return error;
 uint64_t data=be32(header),map=be32(header+4),length=be32(header+8),map_bytes=be32(header+12);
 if(data<16||length<8||data>io->resource_size||length>io->resource_size-data||
    map<data+length||map>io->resource_size||map_bytes>io->resource_size-map)return PLJ110DC_FORMAT;
 error=read_at(io,data,prefix,sizeof(prefix));if(error)return error;
 uint32_t record=be32(prefix),blocks=le32(prefix+4);
 uint64_t expected=(bytes+PLJ110DC_BLOCK-1)/PLJ110DC_BLOCK;
 if(record!=length-4||blocks!=expected||!blocks||4+(uint64_t)blocks*8>record)return PLJ110DC_FORMAT;
 out->base=data+4;out->length=record;out->file_size=bytes;out->blocks=blocks;return 0;
}
static int entry(const struct plj110dc_io *io,const struct plj110dc_resource *r,uint32_t index,uint32_t *offset,uint32_t *length)
{
 if(index>=r->blocks)return PLJ110DC_FORMAT;
 uint8_t raw[8];int error=read_at(io,r->base+4+(uint64_t)index*8,raw,sizeof(raw));if(error)return error;
 *offset=le32(raw);*length=le32(raw+4);
 uint64_t table=4+(uint64_t)r->blocks*8;
 if(*offset<table||!*length||*length>PLJ110DC_INPUT||*offset>r->length||*length>r->length-*offset)return PLJ110DC_FORMAT;
 return 0;
}
int plj110dc_read(const struct plj110dc_io *io,const struct plj110dc_resource *r,uint64_t offset,void *destination,size_t length,struct plj110dc_workspace *w)
{
 if(!io||!r||!w||(!destination&&length)||offset>r->file_size||length>r->file_size-offset)return PLJ110DC_RANGE;
 if(r->base>io->resource_size||r->length>io->resource_size-r->base)return PLJ110DC_FORMAT;
 uint8_t *out=destination;
 while(length) {
  uint32_t index=(uint32_t)(offset/PLJ110DC_BLOCK),start,n;
  int error=entry(io,r,index,&start,&n);if(error)return error;
  /* Check adjacent entries: table aliasing/overlap cannot redirect a block. */
  if(index) {
   uint32_t prior,bytes;error=entry(io,r,index-1,&prior,&bytes);if(error)return error;
   if((uint64_t)prior+bytes>start)return PLJ110DC_FORMAT;
  }
  if(index+1<r->blocks) {
   uint32_t next,bytes;error=entry(io,r,index+1,&next,&bytes);if(error)return error;
   if((uint64_t)start+n>next)return PLJ110DC_FORMAT;
  }
  error=read_at(io,r->base+start,w->input,n);if(error)return error;
  uint64_t base=(uint64_t)index*PLJ110DC_BLOCK,remaining=r->file_size-base;
  size_t expected=remaining<PLJ110DC_BLOCK?(size_t)remaining:PLJ110DC_BLOCK;
  error=plj110dc_decode(io,w->input,n,w->output,expected);if(error)return error;
  size_t skip=(size_t)(offset%PLJ110DC_BLOCK),take=expected-skip;if(take>length)take=length;
  copy(out,w->output+skip,take);out+=take;offset+=take;length-=take;
 }
 return 0;
}
