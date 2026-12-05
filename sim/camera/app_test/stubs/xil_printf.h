/* Host stand-in: console output is printed and kept for the checks. */
void sim_printf(const char *Fmt, ...);
#define xil_printf sim_printf
