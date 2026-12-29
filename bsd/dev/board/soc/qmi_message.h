/*
 * A QMI message read and written by hand: for the few that a driver exchanges itself, where the tables that Linux's helpers want
 * (bsd/dev/board/soc/qmi.c: struct qmi_elem_info) would be longer than the messages.
 *
 * A message is a header of seven bytes -- what it is, a transaction's number that its answer repeats, the message's own number, how
 * many bytes follow -- and then TLVs: a type (one byte), a length (two), a value. All numbers are little endian. Type 2 of every
 * answer is its result: two numbers of 16 bits, 0 and 0 for success. (Linux: include/linux/soc/qcom/qmi.h, drivers/soc/qcom/qmi_encdec.c.)
 *
 * Nothing that is read is believed: a length that leads out of the message ends the search, and a number is taken only from a value
 * that holds it. Nothing that is written leaves its buffer: a message that did not fit has no length at the end, and is not sent.
 */
#ifndef DARWIN_QMI_MESSAGE_H
#define DARWIN_QMI_MESSAGE_H

#include <sys/types.h>
#include <string.h>

/* what a message is (its first byte) */
#define QMI_REQUEST             0
#define QMI_RESPONSE            2
#define QMI_INDICATION          4

/* a result, and the errors that are answered here */
#define QMI_RESULT_SUCCESS      0
#define QMI_RESULT_FAILURE      1
#define QMI_ERR_NONE            0
#define QMI_ERR_INTERNAL        1
#define QMI_ERR_MALFORMED       2

#define QMI_TLV_RESULT          2               /* an answer's result */
#define QMI_HEADER_SIZE        7
#define QMI_TLV_HEADER_SIZE    3

/* ---- read ----------------------------------------------------------------------------------------------------- */

struct qmi_message {
	uint8_t kind;
	uint16_t transaction, id;
	const uint8_t *tlvs;                    /* in the datagram it was read from */
	size_t length;
};

/* The number in `bytes' bytes, the least first. */
static inline uint64_t
qmi_number(const uint8_t *from, unsigned bytes)
{
	uint64_t value = 0;

	for (unsigned i = bytes; i-- > 0;) {
		value = value << 8 | from[i];
	}
	return value;
}

/* The message that a datagram holds. False: it does not hold a whole one. */
static inline bool
qmi_message_read(struct qmi_message *m, const void *data, size_t length)
{
	const uint8_t *from = data;

	if (length < QMI_HEADER_SIZE) {
		return false;
	}
	m->kind = from[0];
	m->transaction = (uint16_t)qmi_number(from + 1, 2);
	m->id = (uint16_t)qmi_number(from + 3, 2);
	m->length = (size_t)qmi_number(from + 5, 2);
	m->tlvs = from + QMI_HEADER_SIZE;
	return m->length <= length - QMI_HEADER_SIZE;
}

/* The value of the first TLV of that type, and its length; NULL: there is none. */
static inline const uint8_t *
qmi_message_tlv(const struct qmi_message *m, uint8_t type, uint16_t *size)
{
	for (size_t at = 0; m->length - at >= QMI_TLV_HEADER_SIZE;) {
		const uint8_t *tlv = m->tlvs + at;
		const uint16_t n = (uint16_t)qmi_number(tlv + 1, 2);

		at += QMI_TLV_HEADER_SIZE;
		if (n > m->length - at) {
			return NULL;
		}
		if (tlv[0] == type) {
			*size = n;
			return tlv + QMI_TLV_HEADER_SIZE;
		}
		at += n;
	}
	return NULL;
}

/* The number that the first `bytes' bytes of that TLV's value are. False, and *value as it was: there is no such TLV, or it is shorter. */
static inline bool
qmi_message_number(const struct qmi_message *m, uint8_t type, unsigned bytes, uint64_t *value)
{
	uint16_t size;
	const uint8_t *from = qmi_message_tlv(m, type, &size);

	if (from == NULL || size < bytes) {
		return false;
	}
	*value = qmi_number(from, bytes);
	return true;
}

/* ... into a number of 32 bits, which is what most of them are */
static inline bool
qmi_message_u32(const struct qmi_message *m, uint8_t type, uint32_t *value)
{
	uint64_t number;

	if (!qmi_message_number(m, type, 4, &number)) {
		return false;
	}
	*value = (uint32_t)number;
	return true;
}

/* An answer's result. False: it does not say. */
static inline bool
qmi_message_result(const struct qmi_message *m, uint16_t *result, uint16_t *error)
{
	uint32_t both;

	if (!qmi_message_u32(m, QMI_TLV_RESULT, &both)) {
		return false;
	}
	*result = (uint16_t)both;
	*error = (uint16_t)(both >> 16);
	return true;
}

/* ---- written -------------------------------------------------------------------------------------------------- */

struct qmi_writer {
	uint8_t *to;
	size_t room, at;
	size_t tlv;                             /* where the open TLV begins; 0: none is open */
	bool full;                              /* something did not fit */
};

static inline void
qmi_write_bytes(struct qmi_writer *w, const void *from, size_t n)
{
	if (w->full || n > w->room - w->at) {
		w->full = true;
		return;
	}
	memcpy(w->to + w->at, from, n);
	w->at += n;
}

static inline void
qmi_write_number(struct qmi_writer *w, uint64_t value, unsigned bytes)
{
	for (unsigned i = 0; i < bytes; i++) {
		const uint8_t byte = (uint8_t)(value >> 8 * i);

		qmi_write_bytes(w, &byte, 1);
	}
}

/* A message begun in `room' bytes at `to'. */
static inline void
qmi_write_begin(struct qmi_writer *w, void *to, size_t room, uint8_t kind, uint16_t transaction, uint16_t id)
{
	*w = (struct qmi_writer){ .to = to, .room = room };
	qmi_write_number(w, kind, 1);
	qmi_write_number(w, transaction, 2);
	qmi_write_number(w, id, 2);
	qmi_write_number(w, 0, 2);              /* (how many follow: qmi_write_end()) */
}

/* A TLV whose value is written piece by piece: begun, and its length put in when it is whole. */
static inline void
qmi_write_open(struct qmi_writer *w, uint8_t type)
{
	const size_t begin = w->at;

	qmi_write_number(w, type, 1);
	qmi_write_number(w, 0, 2);
	w->tlv = begin;
}

static inline void
qmi_write_close(struct qmi_writer *w)
{
	const size_t n = w->at - w->tlv - QMI_TLV_HEADER_SIZE;

	if (!w->full && n > 0xffff) {
		w->full = true;
	}
	if (!w->full) {
		w->to[w->tlv + 1] = (uint8_t)n;
		w->to[w->tlv + 2] = (uint8_t)(n >> 8);
	}
	w->tlv = 0;
}

/* ... and one whose value is a single number, or two of 32 bits */
static inline void
qmi_write_tlv(struct qmi_writer *w, uint8_t type, uint64_t value, unsigned bytes)
{
	qmi_write_open(w, type);
	qmi_write_number(w, value, bytes);
	qmi_write_close(w);
}

static inline void
qmi_write_tlv_pair(struct qmi_writer *w, uint8_t type, uint32_t first, uint32_t second)
{
	qmi_write_tlv(w, type, (uint64_t)second << 32 | first, 8);
}

static inline void
qmi_write_result(struct qmi_writer *w, uint16_t result, uint16_t error)
{
	qmi_write_tlv(w, QMI_TLV_RESULT, (uint32_t)error << 16 | result, 4);
}

/* The message's length, now that it is whole; 0: it did not fit. */
static inline size_t
qmi_write_end(struct qmi_writer *w)
{
	const size_t n = w->at - QMI_HEADER_SIZE;

	if (w->full || n > 0xffff) {
		return 0;
	}
	w->to[5] = (uint8_t)n;
	w->to[6] = (uint8_t)(n >> 8);
	return w->at;
}

#endif /* DARWIN_QMI_MESSAGE_H */
