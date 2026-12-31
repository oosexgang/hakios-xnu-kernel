/*
 * Darwin GSI: what the launcher says (say.c).
 */
#ifndef _GSI_HOST_SAY_H_
#define _GSI_HOST_SAY_H_

/* a line of the launcher's: to its console (stderr), and to the kernel's log as well once say_to_kmsg() was called */
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* say() into the kernel's log too: darwin-launcher's own lines, not the kernel's console */
void say_to_kmsg(void);

#endif /* _GSI_HOST_SAY_H_ */
