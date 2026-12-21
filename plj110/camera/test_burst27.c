#include <assert.h>
#include <stdio.h>
#include "../kernel/src/bsd/dev/plj110_camera_burst.h"

static bool byte_special(uint16_t reg)
{
    return reg==0x0100 || reg==0x0101 || reg==0x0103 || reg==0x0104 ||
        reg==0x0016 || reg==0x0017 || (reg>=0x0a00 && reg<=0x0aff);
}
static bool word_special(uint16_t reg)
{ return reg==0xfcfc || reg==0 || reg==0x6014 || reg==0x6018; }

int main(void)
{
    /* Byte table: consecutive run capped at the FIFO payload, breaks on
     * a gap and before a forbidden control. */
    const uint16_t byte_table[]={
        0x1000,1, 0x1001,2, 0x1002,3, 0x1005,4, 0x1006,5,
        0x0100,0, 0x0101,1, 0x0a00,7, 0x0a01,8};
    assert(plj110_cam_burst_run(byte_table,9,0,1,14,byte_special)==3);
    assert(plj110_cam_burst_run(byte_table,9,3,1,14,byte_special)==2);
    assert(plj110_cam_burst_run(byte_table,9,5,1,14,byte_special)==1);
    assert(plj110_cam_burst_run(byte_table,9,7,1,14,byte_special)==1);
    /* Cap wins over a longer run. */
    uint16_t long_table[2*40];
    for(unsigned i=0;i<40;i++){long_table[2*i]=(uint16_t)(0x2000+i);long_table[2*i+1]=i;}
    assert(plj110_cam_burst_run(long_table,40,0,1,14,byte_special)==14);
    assert(plj110_cam_burst_run(long_table,40,14,1,14,byte_special)==14);
    assert(plj110_cam_burst_run(long_table,40,39,1,14,byte_special)==1);

    /* Word table (ultra-wide): step 2, cap 7, page switch stays single
     * and terminates the run before it. */
    const uint16_t word_table[]={
        0x2000,1, 0x2002,2, 0x2004,3, 0xfcfc,0x4000,
        0x3000,4, 0x3002,5, 0x6014,1, 0x6016,6};
    assert(plj110_cam_burst_run(word_table,8,0,2,7,word_special)==3);
    assert(plj110_cam_burst_run(word_table,8,3,2,7,word_special)==1);
    assert(plj110_cam_burst_run(word_table,8,4,2,7,word_special)==2);
    assert(plj110_cam_burst_run(word_table,8,6,2,7,word_special)==1);
    uint16_t long_word[2*30];
    for(unsigned i=0;i<30;i++){long_word[2*i]=(uint16_t)(0x4000+2*i);long_word[2*i+1]=i;}
    assert(plj110_cam_burst_run(long_word,30,0,2,7,word_special)==7);

    /* Degenerate input. */
    assert(plj110_cam_burst_run(NULL,0,0,1,14,byte_special)==0);
    assert(plj110_cam_burst_run(byte_table,9,9,1,14,byte_special)==0);
    assert(plj110_cam_burst_run(byte_table,9,0,1,0,byte_special)==0);
    puts("burst27 run detection ok");
    return 0;
}
