#ifdef __APPLE__
#include_next <sys/ioccom.h>    /* (<sys/ioctl.h> there is an #include of it) */
#else
#include <sys/ioctl.h>
#endif
#include "../fakekernel.h"
