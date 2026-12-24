/*
 * What the DSP may call in us over FastRPC (bsd/dev/board/soc/fastrpc.c carries the calls): the interfaces a process on Android offers it, by
 * the name
 * the DSP opens them with. Two of them are bsd/dev/board/soc/fastrpc_local.c's, remotectl and apps_std, the second a file system that can
 * only be read; the third, apps_mem, gives it memory, and is the carrier's.
 *
 * A call's arguments are buffers: the first the method's plain words, the others its strings and sequences. Everything in them is the DSP's
 * word, of another processor with a firmware of its own: lengths, numbers and strings are checked here.
 */
#ifndef DARWIN_FASTRPC_LOCAL_H
#define DARWIN_FASTRPC_LOCAL_H

#include <stdbool.h>
#include <mach/mach_types.h>
#include <sys/types.h>

#define FRPC_MAX_ARGS           8

/* What a method answers, as Qualcomm numbers it (AEEStdErr.h). */
#define AEE_EFAILED             1
#define AEE_ENOMEMORY           2
#define AEE_EBADPARM            14
#define AEE_EUNSUPPORTED        20

/* The handles of ours, which remotectl gives for the interfaces' names. */
enum { FRPC_REMOTECTL = 0, FRPC_APPS_STD = 1, FRPC_APPS_MEM = 2 };

struct frpc_buffers {
	uint32_t n;
	struct {
		const uint8_t *data;
		uint32_t length;
	} b[FRPC_MAX_ARGS];
};

/* The word at byte AT of the plain words; 0: they do not go so far. */
extern uint32_t darwin_frpc_word(const struct frpc_buffers *in, uint32_t at);
/* COUNT buffers as the DSP has packed them, {length, to a multiple of 8, the bytes} each, in the LENGTH bytes at DATA. False: they are not. */
extern bool darwin_frpc_unpack(const uint8_t *data, uint32_t length, uint32_t count, struct frpc_buffers *in);
/* Our answer's packed the same way into ROOM bytes; its length, 0: it does not fit. */
extern uint32_t darwin_frpc_pack(uint8_t *to, uint32_t room, uint8_t *const *out, const uint32_t *out_length, uint32_t count);

/*
 * The sizes of the COUNT buffers that a method fills, from its arguments (none over FRPC_OUT_MOST). False: this is no method of ours with
 * that many.
 */
#define FRPC_OUT_MOST           (64u * 1024)
extern bool darwin_frpc_out_sizes(uint32_t handle, uint32_t method, const struct frpc_buffers *in, uint32_t count, uint32_t *sizes);
/* remotectl's and apps_std's methods; the result is the DSP's, 0 or an AEE_E.... */
extern uint32_t darwin_frpc_local_call(uint32_t handle, uint32_t method, const struct frpc_buffers *in, uint8_t *const *out,
    const uint32_t *out_length);

/*
 * The files: sensors/ of the board's firmware, at Android's paths, with a list of them, "manifest". False: there is none, and the DSP finds
 * nothing. Closed: what it left open as well.
 */
extern bool darwin_frpc_files_open(const char *firmware);
extern void darwin_frpc_files_close(void);

struct frpc_counts {
	uint32_t opens, reads, missing, refused;
};
extern struct frpc_counts darwin_frpc_counts(void);

#endif /* DARWIN_FASTRPC_LOCAL_H */
