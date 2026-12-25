/*
 * The planes of a Snapdragon's display controller (DPU 5 to 10): which source pipes a chip has, and what is written for a stack
 * of pictures that the controller fetches and blends itself, every refresh, instead of a processor drawing them into one.
 *
 * Nothing here touches a register: the writes are listed, and the display's driver (MiniIOMobileFramebuffer.cpp) makes them. The
 * chip is known by the version its controller answers with, so that no phone's file has to say any of it.
 */
#ifndef _IOKIT_DISPLAYPLANES_H
#define _IOKIT_DISPLAYPLANES_H

#include <stdbool.h>
#include <stdint.h>

/* a source pipe (SSPP), by Linux's names for them: those with a scaler are VIG */
enum {
	PIPE_VIG0, PIPE_VIG1, PIPE_VIG2, PIPE_VIG3,
	PIPE_DMA0, PIPE_DMA1, PIPE_DMA2, PIPE_DMA3, PIPE_DMA4, PIPE_DMA5,
	PIPES,
	PIPE_NONE = PIPES
};

/* the blocks the writes go to; a pipe's are PLANE_PIPE + its number */
enum { PLANE_TOP, PLANE_CTL, PLANE_MIXER, PLANE_PIPE };

#define PLANE_MIXERS    6
#define PLANE_STAGES    4                       /* pictures over one another, at most (every chip's mixer has as many) */
#define PLANE_LAYERS    5                       /* the control path's registers that say what is on which stage of a mixer */
#define PLANE_WRITES    96

struct plane_chip {
	uint32_t        major, minor;
	uint32_t        pipes;                  /* bit per PIPE_* */
};

struct plane_write {
	const char *    name;
	uint32_t        block, at, value;
};

struct plane_writes {
	struct plane_write      list[PLANE_WRITES];
	unsigned                count;
	bool                    over;           /* more than fit: none of them may be made */
};

/* a rectangle of 32-bit pixels of a buffer laid out as the panel is: shown where it is in it, at its own size */
struct plane_picture {
	uint32_t        address, stride;        /* the buffer's */
	uint32_t        x, y, width, height;
};

/* how urgent a pipe's fetches are, as the firmware set it for the pipe it left running */
struct plane_urgency {
	uint32_t        danger, safe, creq[2], control;
};

/* ---- where things are, from the MDP's first register (its version) on ---- */

uint32_t        planePipeAt(unsigned pipe);
uint32_t        planeMixerAt(unsigned mixer);
unsigned        planePipeOf(uint32_t at);               /* the pipe there, PIPE_NONE: none */
uint32_t        planeLayerAt(unsigned mixer, unsigned layer);  /* in the control path; 0 for LAYER 0 of mixer 0 */

/* ---- what a chip has ---- */

/* the chip whose controller answers VERSION: false for one not known here, which is left alone */
bool            planeChip(uint32_t version, struct plane_chip * chip);
/* the switch that holds a pipe's clock on: its block, register and bit */
void            planeClock(const struct plane_chip * chip, unsigned pipe, uint32_t * block, uint32_t * at, uint32_t * bit);
/* the pipe for one more picture, TAKEN (bits) being in use: those without a scaler first */
unsigned        planeFree(const struct plane_chip * chip, uint32_t taken);
/* the pipes LAYERS, a mixer's registers in the control path, have on a stage */
uint32_t        planeStaged(const uint32_t layers[PLANE_LAYERS]);
/* the bits of CTL_FLUSH that have PIPES' new registers taken at the next refresh; and a MIXER's, with the control path's own */
uint32_t        planeFlush(uint32_t pipes);
uint32_t        planeMixerFlush(unsigned mixer);

/* ---- what is written ---- */

/* PIPE set to fetch PICTURE; all it needs, whatever it did before */
void            planeShow(struct plane_writes * out, unsigned pipe, const struct plane_picture * picture,
		    const struct plane_urgency * urgency);
/* the pipe's pixels blended by their alpha, from here on */
void            planeAlpha(struct plane_writes * out, unsigned pipe);
/* PIPES[0 .. COUNT) over one another on MIXER, the first at the bottom, by premultiplied alpha; black where none reaches */
void            planeStack(struct plane_writes * out, const struct plane_chip * chip, unsigned mixer, const unsigned * pipes,
		    unsigned count);

#endif /* _IOKIT_DISPLAYPLANES_H */
