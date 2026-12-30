#ifndef HAKIOS_ADSP_SM8650_H
#define HAKIOS_ADSP_SM8650_H

#include <stdbool.h>
#include <stdint.h>

struct sm8650_apr_answer {
	uint32_t opcode, token, length;
	uint32_t words[64];
};

typedef bool (*sm8650_apr_events_t)(uint8_t service, uint16_t port, uint32_t opcode, uint32_t token,
    const uint32_t *payload, uint32_t length);
typedef bool (*sm8650_gpr_events_t)(uint32_t from_port, uint32_t opcode, uint32_t token,
    const uint32_t *payload, uint32_t length);
typedef void (*sm8650_qrtr_input_t)(uint32_t to_port, uint32_t from_node, uint32_t from_port,
    const uint8_t *data, uint32_t length);
typedef void (*sm8650_fastrpc_answer_t)(uint64_t context, int32_t retval);

#define SM8650_GPR_NOT_SENT 0xffffffffu

void hakios_adsp_sm8650_init(void);
void hakios_adsp_sm8650_stop(void);
void hakios_adsp_sm8650_quiesce(void);

const uint8_t *hakios_tar_image_file(const char *name, uint64_t *size);
const uint8_t *hakios_adsp_sm8650_fw_file(const char *name, uint64_t *size);
void hakios_adsp_sm8650_fw_free(const uint8_t *data, uint64_t size);

bool hakios_adsp_sm8650_apr(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode,
    const void *payload, uint32_t length, uint32_t wait_ms, struct sm8650_apr_answer *answer);
void hakios_adsp_sm8650_apr_events(sm8650_apr_events_t handler);

bool hakios_adsp_sm8650_gpr(uint32_t to_port, uint32_t token, uint32_t opcode,
    const void *payload, uint32_t length, uint32_t wait_ms, struct sm8650_apr_answer *answer);
void hakios_adsp_sm8650_gpr_events(sm8650_gpr_events_t handler);
void hakios_adsp_sm8650_gpr_port(uint32_t port);

bool hakios_adsp_sm8650_fastrpc_open(void);
bool hakios_adsp_sm8650_fastrpc(uint32_t domain, uint32_t handle, uint32_t scalars,
    uint64_t address, uint64_t size, uint32_t ms, int32_t *retval);
int hakios_adsp_sm8650_fastrpc_send(int32_t pid, int32_t tid, uint64_t context, uint32_t handle,
    uint32_t scalars, uint64_t address, uint64_t size);
void hakios_adsp_sm8650_fastrpc_answers(uint32_t domain, sm8650_fastrpc_answer_t handler);

int hakios_adsp_sm8650_assign(uint64_t physical, uint64_t size, const uint32_t *from,
    unsigned from_count, const uint32_t *to, unsigned to_count);
void hakios_adsp_sm8650_assign_bridge(bool on);
extern int hakios_adsp_sm8650_bridge_result;
extern int hakios_adsp_sm8650_bridge_enable_result;

bool hakios_adsp_sm8650_qrtr_port(uint32_t port, sm8650_qrtr_input_t input);
bool hakios_adsp_sm8650_qrtr_service(uint32_t service, uint32_t *node, uint32_t *port);
int hakios_adsp_sm8650_qrtr_send(uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const void *data, uint32_t length);

#endif /* HAKIOS_ADSP_SM8650_H */
