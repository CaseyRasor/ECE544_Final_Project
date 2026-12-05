/* Host stand-in: register accesses go to the wb_camera model (driver unit test only). */
#include "xil_types.h"
u32  model_in32(UINTPTR a);
void model_out32(UINTPTR a, u32 v);
#define Xil_In32(a)     model_in32((UINTPTR)(a))
#define Xil_Out32(a, v) model_out32((UINTPTR)(a), (u32)(v))
#define Xil_In16(a)     ((u16)model_in32((UINTPTR)(a)))
#define Xil_Out16(a, v) model_out32((UINTPTR)(a), (u32)(v))
