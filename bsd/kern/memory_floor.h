/*
 * A floor under the memory limits launchd gives a few of the system's programs. kern_exec.c applies it; it is kept here,
 * apart, so that tests/memory_floor_test.c runs it on the host.
 *
 * Apple's jetsam properties give lsd, the LaunchServices daemon, a limit of a few megabytes (16 MB while it is active,
 * 12 MB while it is not, on the iPhone the OnePlus Nord 2 port read them from), and installd, pkd, fileproviderd and
 * containermanagerd little more. A LaunchServices database built from nothing -- the first boot of a system image, an
 * application installed from a file -- took lsd past that on that port: the kernel killed it for its limit
 * (JETSAM_REASON_MEMORY_PERPROCESSLIMIT), the database was never finished, an application installed then did not
 * start and PlugInKit's lookups failed. A limit of its own under the floor is raised to the floor; a process without
 * one (-1 or 0: the system's) is left as it is, and so are whether the limit is fatal and the process's priority.
 * After the OnePlus Nord 2 port of iOS (frxncyyy/ios-denniz, its piece 0732; APSL 2.0), which found lsd killed so.
 *
 * And two that draw. Metal's compiler is a service of its own on an iPhone; here it is in the program that draws, with the
 * GPU's driver. iconservicesagent may have 200 MB at work and 15 idle, and was killed twice in one
 * run of iOS 27 on a POCO X5 Pro (30.12.2026); the next icon waited for a new one,
 * which compiled its shaders again. WidgetRenderer has 115 and 45. Theirs is a floor of their own, MEMORY_FLOOR_DRAWS_MB.
 *
 *   boot-arg memfloor=MB   the floor, in megabytes (MEMORY_FLOOR_DEFAULT_MB when not given; 0: none)
 */
#ifndef MEMORY_FLOOR_H
#define MEMORY_FLOOR_H

#define MEMORY_FLOOR_DEFAULT_MB 128

#define MEMORY_FLOOR_DRAWS_MB 200

/* the daemons, by the name the kernel knows a process by (p_name, or p_comm when that is empty), and the least each has */
static const struct { const char *name; int32_t least; } memory_floor_names[] = {
	{ "lsd", 0 }, { "installd", 0 }, { "pkd", 0 }, { "fileproviderd", 0 }, { "containermanagerd", 0 },
	{ "iconservicesagent", MEMORY_FLOOR_DRAWS_MB }, { "WidgetRenderer_Default", MEMORY_FLOOR_DRAWS_MB },
};

/* The floor of the process named NAME, where FLOOR is the common one; 0: it has none. */
static inline int32_t
memory_floor_for(const char *name, int32_t floor)
{
	if (name == NULL || floor <= 0) {
		return 0;
	}
	for (unsigned i = 0; i < sizeof(memory_floor_names) / sizeof(memory_floor_names[0]); i++) {
		if (strcmp(name, memory_floor_names[i].name) == 0) {
			return floor > memory_floor_names[i].least ? floor : memory_floor_names[i].least;
		}
	}
	return 0;
}

/*
 * The limits of the process named NAME, *ACTIVE and *INACTIVE (megabytes), raised to its floor (FLOOR, or its own) where they are
 * its own (more than 0) and under it: 1 when one of them was, else 0 and both as they were.
 */
static inline int
memory_floor_raise(const char *name, int32_t floor, int32_t *active, int32_t *inactive)
{
	int raised = 0;

	floor = memory_floor_for(name, floor);
	if (floor == 0) {
		return 0;
	}
	if (*active > 0 && *active < floor) {
		*active = floor;
		raised = 1;
	}
	if (*inactive > 0 && *inactive < floor) {
		*inactive = floor;
		raised = 1;
	}
	return raised;
}

#endif /* MEMORY_FLOOR_H */
