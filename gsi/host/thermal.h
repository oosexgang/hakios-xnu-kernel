/*
 * Darwin GSI: keeping the phone from getting hot, as native Darwin does (thermal.c).
 */
#ifndef _GSI_HOST_THERMAL_H_
#define _GSI_HOST_THERMAL_H_

/* darwin-launcher's own process for it started, given darwin-launcher's boot-args (thermal=0: none, the phone's own) */
void thermal_start(int nargs, char **args);
/* that process: darwin-launcher --thermal BOOT-ARG... */
int thermal_main(int nargs, char **args);

#endif /* _GSI_HOST_THERMAL_H_ */
