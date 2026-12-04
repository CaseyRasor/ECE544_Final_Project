/* Host stand-in: usleep() advances the model's time (driver unit test only). */
void model_usleep(unsigned long us);
#define usleep(us) model_usleep(us)
