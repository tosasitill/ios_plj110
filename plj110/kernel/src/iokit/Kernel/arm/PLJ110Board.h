/*
 * The boot CPU selects the board from the bounded ADT compatible list after
 * PE_init_platform. Keep MT6789 and MT6993 distinct: neither may enter the
 * Qualcomm fixed-MMIO paths, and PLJ110 must never run an X676C power sequence.
 */
#ifndef _IOKIT_ARM_PLJ110BOARD_H
#define _IOKIT_ARM_PLJ110BOARD_H

#include <arm64/plj110_early.h>

static inline bool
plj110_board_x676c(void)
{
	return plj110_early_is_x676c() != 0;
}

static inline bool
plj110_board(void)
{
	return plj110_early_is() != 0;
}

static inline bool
plj110_board_qcom(void)
{
	return !plj110_board_x676c() && !plj110_board();
}

#endif /* _IOKIT_ARM_PLJ110BOARD_H */
