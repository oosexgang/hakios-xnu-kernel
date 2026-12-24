/*
 * Darwin arch/um: keeping the phone from getting hot, as native Darwin does (thermal.c).
 */
#ifndef _UM_HOST_THERMAL_H_
#define _UM_HOST_THERMAL_H_

/* umk's own process for it started, given umk's boot-args (thermal=0: none, the phone's own) */
void thermal_start(int nargs, char **args);
/* that process: umk --thermal BOOT-ARG... */
int thermal_main(int nargs, char **args);

#endif /* _UM_HOST_THERMAL_H_ */
