/*
 * A boot argument that is a switch: "name=1" in the kernel's command line turns it on.
 *
 * Read through here it is in Documentation/boot-args.md, which tools/bootargs.py writes from the sources: what it does is the comment in
 * the same file that names it as `name='.
 */
#ifndef DARWIN_OPTION_H
#define DARWIN_OPTION_H

#include <mach/mach_types.h>
#include <sys/types.h>
#include <pexpert/pexpert.h>

/* Whether it was given, and not as 0. */
static inline bool
darwin_boot_option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

#endif /* DARWIN_OPTION_H */
