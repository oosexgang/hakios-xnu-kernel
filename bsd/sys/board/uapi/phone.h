/*
 * Text messages and calls, as the kernel's modem driver (bsd/dev/board/modem/wms.c, voice.c) gives them to the system's programs and takes
 * them. A message goes both ways as the network has it, a TPDU of 3GPP TS 23.040: what is in it is the programs' (userland's
 * components/cellular/phone_pdu.h). All of it is for the programs of the system alone (bsd/dev/board/modem/phone_access.h).
 *
 *   kern.darwin.sms_in      written: the sequence (uint32_t) of the last message seen, 0 for none; read: the next one, a struct
 *                           darwin_sms_message, or nothing
 *   kern.darwin.sms_done    written: the sequence of a message that is kept now: the modem forgets it, and it is not given again
 *   kern.darwin.sms_send    written: a struct darwin_sms_request; its answer comes later in
 *   kern.darwin.sms_sent    written: the sequence of the last answer seen; read: the next one, a struct darwin_sms_answer, or nothing
 *   kern.darwin.calls       read: a struct darwin_calls
 *   kern.darwin.call_ctrl   written: "dial=NUMBER", "answer=ID", "end=ID", "tone=ID,DIGIT"
 */
#ifndef DARWIN_UAPI_PHONE_H
#define DARWIN_UAPI_PHONE_H

#include <stdint.h>

#define DARWIN_SMS_TPDU_MAX     176             /* (the longest of 23.040 is 164) */

struct darwin_sms_message {
	uint32_t sequence;                      /* 1 and on */
	uint32_t length;
	uint8_t tpdu[DARWIN_SMS_TPDU_MAX];
};

struct darwin_sms_request {
	uint32_t token;                         /* the program's own, repeated in the answer */
	uint32_t length;
	uint8_t tpdu[DARWIN_SMS_TPDU_MAX];
};

struct darwin_sms_answer {
	uint32_t sequence, token;
	uint32_t sent;                          /* 1: the network took it */
	uint32_t error;                         /* the modem's (QMI), or ~0: it went away before it answered */
	uint32_t rp_cause, tp_cause;            /* the network's (3GPP TS 24.011, 23.040), 0 where it gave none */
};

#define DARWIN_CALLS_MAX        8
#define DARWIN_CALL_NUMBER_MAX  40

/* a call's state (QMI VOICE) */
#define DARWIN_CALL_ORIGINATING 1
#define DARWIN_CALL_INCOMING    2
#define DARWIN_CALL_TALKING     3
#define DARWIN_CALL_CONNECTING  4
#define DARWIN_CALL_ALERTING    5               /* it rings over there */
#define DARWIN_CALL_HELD        6
#define DARWIN_CALL_WAITING     7               /* another comes in meanwhile */
#define DARWIN_CALL_ENDING      8
#define DARWIN_CALL_ENDED       9
#define DARWIN_CALL_SETUP       10

struct darwin_call {
	uint8_t id, state;
	uint8_t outgoing;
	uint8_t hidden;                         /* the caller keeps the number back */
	char number[DARWIN_CALL_NUMBER_MAX];    /* empty: not known */
};

struct darwin_calls {
	uint32_t changes;                       /* so many times it has been another list */
	uint32_t there;                         /* 1: the modem's voice service is there */
	uint32_t refused, refused_error;        /* so many commands were refused, and the last one's error (QMI) */
	uint32_t count;
	struct darwin_call call[DARWIN_CALLS_MAX];
};

#endif /* DARWIN_UAPI_PHONE_H */
