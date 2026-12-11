/* Host stand-in (app unit test only): the interrupt-enable bit is modelled,
 * so a driver's critical section really holds interrupts off (app_model.c). */
#ifndef MB_INTERFACE_H
#define MB_INTERFACE_H
#include <stdint.h>
uint32_t sim_msr(void);
void     sim_irq_enable(int on);
static inline uint32_t mfmsr(void) { return sim_msr(); }
#define microblaze_disable_interrupts() sim_irq_enable(0)
#define microblaze_enable_interrupts()  sim_irq_enable(1)
#endif
