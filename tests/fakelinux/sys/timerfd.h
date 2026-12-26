/* Linux's timer descriptors, for the build machine: the numbers and the types, the test is the timer */
#ifndef FAKELINUX_SYS_TIMERFD_H
#define FAKELINUX_SYS_TIMERFD_H

#include <time.h>

#define TFD_CLOEXEC                     02000000
#define TFD_TIMER_ABSTIME               1
#define TFD_TIMER_CANCEL_ON_SET         2

#ifdef __APPLE__
struct itimerspec {
	struct timespec it_interval, it_value;
};
#endif

int timerfd_create(int clock, int flags);
int timerfd_settime(int fd, int flags, const struct itimerspec *new_value, struct itimerspec *old_value);

#endif
