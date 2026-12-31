/*
 * Text that others write (a processor's last words, the names of its entries and channels, a network's name, an error's
 * message), made fit for the log and for a sysctl: no byte of it may move the console's cursor, colour it or begin a
 * line of its own.
 */
#ifndef DARWIN_TEXT_H
#define DARWIN_TEXT_H

#include <mach/mach_types.h>
#include <sys/types.h>

/*
 * At most `size' bytes of `from', up to a zero, into `to', every byte that is not printable ASCII (0x20 to 0x7e) a '?';
 * always ended by a zero where there is room for one. `to' may be `from'. Returns `to'.
 */
static inline char *
darwin_printable(char *to, size_t to_size, const void *from, size_t size)
{
	const uint8_t *in = from;
	size_t n;

	if (to_size == 0) {
		return to;
	}
	for (n = 0; n < size && n < to_size - 1 && in[n] != 0; n++) {
		to[n] = in[n] >= 0x20 && in[n] <= 0x7e ? (char)in[n] : '?';
	}
	to[n] = 0;
	return to;
}

#endif /* DARWIN_TEXT_H */
