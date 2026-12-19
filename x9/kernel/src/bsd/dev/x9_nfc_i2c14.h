#pragma once
/* MT6991 I2C14 (SN220T) register plan. Sources: live DT constants in
 * x9/nfc/sn220.h; i2c-mt65xx.c offsets/control/DMA; camera AP bus
 * (x9_camera_mt6993.inc) gate CLR at wrap+0xe04, FIFO pattern.
 * Pure header: host-testable, no IOKit/MMIO. */
#include <stdint.h>
enum { X9NFC_DATA=0x00, X9NFC_SLAVE=0x04, X9NFC_MASK=0x08, X9NFC_STAT=0x0c,
  X9NFC_CTRL=0x10, X9NFC_LEN=0x14, X9NFC_TRANS=0x18, X9NFC_DELAY=0x1c,
  X9NFC_TIMING=0x20, X9NFC_START=0x24, X9NFC_EXT=0x28, X9NFC_IO=0x34,
  X9NFC_FIFO_CLR=0x38, X9NFC_AUX=0x44, X9NFC_DIV=0x48, X9NFC_SOFT_RST=0x50,
  X9NFC_MULTI=0x8c, X9NFC_ADDR94=0x94, X9NFC_FIFO=0xf4, X9NFC_DEBUG=0xe8 };
/* NOTE slave addr reg: camera uses 0x94 (mt6991 aux), upstream 0x04 is
 * OFFSET_SLAVE_ADDR in generic map; camera-proven on this SoC is 0x94. */
enum { X9NFC_DMA_INT_FLAG=0x00, X9NFC_DMA_INT_EN=0x04, X9NFC_DMA_EN=0x08,
  X9NFC_DMA_RST=0x0c, X9NFC_DMA_CON=0x18, X9NFC_DMA_TX_ADDR=0x1c,
  X9NFC_DMA_RX_ADDR=0x20, X9NFC_DMA_TX_LEN=0x24, X9NFC_DMA_RX_LEN=0x28,
  X9NFC_DMA_TX_4G=0x54, X9NFC_DMA_RX_4G=0x58 };
#define X9NFC_CTRL_BASE ((1u<<3)|(1u<<5))        /* CLK_EXT|ACKERR_DET */
#define X9NFC_CTRL_DMA  (X9NFC_CTRL_BASE|(1u<<2)|(1u<<8)|(1u<<9))
#define X9NFC_FIFO_BYTES 16u
#define X9NFC_GATE_CLR_OFF 0xe04u                 /* wrap base +0xe04 */
static inline int x9nfc_use_dma(unsigned len){ return len>X9NFC_FIFO_BYTES; }
/* APDMA con word: RX=1 TX=0, apdma_sync adds SKIP_CONFIG|ASYNC. */
static inline uint32_t x9nfc_dma_con(int rx){
  return (rx?1u:0u)|(1u<<4)|(1u<<2); }
static inline uint32_t x9nfc_slave_reg(uint8_t addr7,int rx){
  return ((uint32_t)addr7<<1)|(rx?1u:0u); }
