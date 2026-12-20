#ifdef __APPLE__
#include_next <sys/errno.h>     /* this machine's own <errno.h> is only an #include of it */
#endif
#include "../fakekernel.h"
