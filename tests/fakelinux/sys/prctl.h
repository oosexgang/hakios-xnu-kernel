/* As much of Linux's <sys/prctl.h> as darwin-launcher's processes ask for, for the build machine */
#ifndef FAKE_SYS_PRCTL_H
#define FAKE_SYS_PRCTL_H

#define PR_SET_PDEATHSIG 1
#define PR_SET_NAME     15
static inline int
prctl(int option, ...)
{
	return option == PR_SET_NAME ? 0 : -1;
}

#endif
