/* Host stand-in (app unit test only). */
#include <stdint.h>
static inline uint32_t mfmsr(void) { return 2U; }
#define microblaze_disable_interrupts() ((void)0)
#define microblaze_enable_interrupts()  ((void)0)
