/* Host stand-in: console output is printed and kept for the checks. */
#include <stdarg.h>
void sim_printf(const char *Fmt, ...);
void sim_vprintf(const char *Fmt, va_list Args);
#define xil_printf sim_printf
#define xil_vprintf sim_vprintf
