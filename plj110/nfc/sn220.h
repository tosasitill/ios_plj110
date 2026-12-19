#pragma once
/* SN220T on PLJ110: all mt6993_*_sn220.dtsi variants identical wiring.
 * i2c14 400kHz addr 0x28, IRQ pio213, VEN/RSTN pio19, CLKREQ pio18,
 * VBAT pio15. eSE on spi5 (Apple Pay out of scope). No fw-dwl pin. */
#define SN220_I2C_BUS 14
#define SN220_I2C_ADDR 0x28
#define SN220_GPIO_IRQ 213
#define SN220_GPIO_VEN 19
#define SN220_GPIO_CLKREQ 18
#define SN220_GPIO_VBAT 15
/* I2C14 controller, live DT (.local/plj110/modem/live.dtb): /aliases
 * i2c14=/soc/i2c@162c0000 (mediatek,mt6991-i2c, status okay), child
 * nq@28 compatible nxp,sn-nci, nxp,sn-irq/ven-rstn/clkreq/vbat =
 * GPIO 213/19/18/15 (matches above). reg[0]=MMIO, reg[1]=APDMA. */
#define SN220_I2C14_BASE 0x162c0000u
#define SN220_I2C14_SIZE 0x40000u
#define SN220_I2C14_APDMA_BASE 0x16510000u
#define SN220_I2C14_APDMA_SIZE 0x10000u
#define SN220_I2C14_SPI 286u          /* interrupts <0 0x11e 4 0>; INTID 318 */
#define SN220_I2C14_SCL_GPIO 182u     /* scl-gpio-id 0xb6 */
#define SN220_I2C14_SDA_GPIO 183u     /* sda-gpio-id 0xb7 */
#define SN220_I2C14_FREQ_HZ 400000u   /* clock-frequency 0x61a80 */
/* clocks: main = clock-controller@16300000 (mt6993 imp_iic_wrap) id 5,
 * dma = clock-controller@16640000 (mt6993 peri_cfg_ao) id 0x36.
 * i2c-clock-info <0x16300e00 0x8>: gate reg in imp_iic_wrap +0xe00, bit3.
 * No pinctrl node for GPIO182/183 in live DT: pinmux mode still TBD. */
#define SN220_I2C14_CLK_MAIN_BASE 0x16300000u
#define SN220_I2C14_CLK_MAIN_ID 5u
#define SN220_I2C14_CLK_DMA_BASE 0x16640000u
#define SN220_I2C14_CLK_DMA_ID 0x36u
#define SN220_I2C14_GATE_REG 0x16300e00u
#define SN220_I2C14_GATE_BIT 0x8u
