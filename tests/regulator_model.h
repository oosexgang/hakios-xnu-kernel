/*
 * RPMh's regulators as the kernel's service hands them to a driver (bsd/dev/board/soc/soc.h's darwin_soc_regulator_on() and _off()), for
 * the tests of the drivers that switch a supply or two: each request goes to the test as the writes RPMh would see, so that a test says
 * what becomes of the phone, and may refuse. How the service itself sends them is soc_test.c's.
 *
 * The test gives, after including this:
 *   regulator_at()      where the regulator of that name is; 0: RPMh has none
 *   regulator_asked()   the writes of one request: the voltage, the enable and the mode, or the enable alone. NULL, or what went wrong: REGULATOR_NO_ANSWER
 *                       after a request that was sent, and may be in force
 */
#ifndef REGULATOR_MODEL_H
#define REGULATOR_MODEL_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "board/soc.h"

#define REGULATOR_NO_ANSWER     "no answer to the request"     /* (bsd/dev/board/soc/rpmh.h's RPMH_SAYS_NO_ANSWER) */

static uint32_t regulator_at(const char *name);
static const char *regulator_asked(const uint32_t *address, const uint32_t *value, unsigned count);

/* requests made with RPMh's lock, as all are while the kernel runs, and those on the way back to the loader, where it must not be taken */
static volatile unsigned regulator_locks, regulator_unlocked;

const char *
darwin_soc_regulator_on(const char *name, uint32_t millivolts, uint32_t *voted)
{
	const uint32_t at = regulator_at(name), address[3] = { at, at + 4, at + 8 }, value[3] = { millivolts, 1, 7 };
	const char *problem;

	if (at == 0) {
		return "RPMh has no regulator of that name";
	}
	regulator_locks++;
	problem = regulator_asked(address, value, 3);
	if (problem == NULL || strcmp(problem, REGULATOR_NO_ANSWER) == 0) {
		*voted = at;
	}
	return problem;
}

const char *
darwin_soc_regulator_off(uint32_t *voted, bool leaving)
{
	const uint32_t address = *voted + 4, off = 0;
	const char *problem;

	if (*voted == 0) {
		return NULL;
	}
	if (leaving) {
		regulator_unlocked++;
	} else {
		regulator_locks++;
	}
	problem = regulator_asked(&address, &off, 1);
	if (problem == NULL) {
		*voted = 0;
	}
	return problem;
}

#endif /* REGULATOR_MODEL_H */
