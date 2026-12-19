/* PLJ110 timer/IPI delivery is scheduled software activity, not an external
 * entropy source. Keep the existing collector behavior on other PLJ110 boards.
 * Spurious GIC interrupts have already returned before this predicate. */
#ifndef PLJ110_IRQ_ENTROPY_H
#define PLJ110_IRQ_ENTROPY_H
static inline int
plj110_irq_entropy_allowed(int is_plj110, unsigned int intid, unsigned int timer_intid)
{
 return !is_plj110 || (intid >= 16 && intid != timer_intid);
}
#endif
