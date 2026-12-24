/* As much of Linux's <sys/random.h> as darwin-launcher asks for, for the build machine (workbench/gsi_tree_test.c answers) */
#ifndef FAKE_SYS_RANDOM_H
#define FAKE_SYS_RANDOM_H

#include <sys/types.h>

#define GRND_NONBLOCK   1u
ssize_t getrandom(void *buffer, size_t n, unsigned flags);

#endif
