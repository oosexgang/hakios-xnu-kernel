/* What the phone says of itself (phone.c), for ui.h's UI_PHONE. ROOT goes before every path: "" on a phone, a directory in the tests. */
#ifndef _GSI_SETUP_PHONE_H_
#define _GSI_SETUP_PHONE_H_

#include <stdbool.h>
#include <stddef.h>

#include "ui.h"

void phone_read(struct ui *u, const char *root);
/* the battery alone, which changes while the screens are shown */
void phone_battery(struct ui *u, const char *root);
/* a GPU as it is sold, of what its driver calls it */
void phone_gpu_name(const char *said, char *to, size_t size);
/* the memory the phone was sold with, by what the kernel counts */
int phone_memory_gb(unsigned long kb);

#endif /* _GSI_SETUP_PHONE_H_ */
