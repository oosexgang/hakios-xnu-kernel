#!/usr/bin/env bash
# Write bsd/dev/board/net/wlfw_ath11k.h: ath11k's WLFW message descriptions (qmi.h's structures
# and defines, qmi.c's qmi_elem_info tables) and the WCN6750's copy-engine pipe/service
# tables (hw.c's qca6390 ones, which core.c gives the WCN6750), taken out of ath11k's
# sources. bsd/dev/board/net/wlfw.c includes the result; without it step 15 of wifi_step=N says the
# exchange is not built in. The output is ath11k's text (BSD-3-Clause-Clear) and is not
# kept in the repository (gitignored), as tests/qmi/extract.py does for the tests.
#
# usage: tools/mk-wlfw.sh [ATH11K_DIR]   (default: where makedefs/lx/build.sh fetch puts them)
set -euo pipefail
# GNU tools / python3 where the Mac setup put them, before the system's
[ -d "$HOME/darwin_kernel/env/bin" ] && PATH=$HOME/darwin_kernel/env/bin:$PATH
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
ATH11K=${1:-}
if [ -z "$ATH11K" ]; then
	# shellcheck source=../makedefs/env.sh
	source "$ROOT/makedefs/env.sh"
	ATH11K=$XNUDEPS/build/ath11k/src/ath11k
fi
for f in qmi.c qmi.h hw.c core.c ce.h htc.h; do
	[ -f "$ATH11K/$f" ] || { echo "mk-wlfw.sh: no ath11k sources at $ATH11K ($f missing; makedefs/lx/build.sh fetch)" >&2; exit 1; }
done
command -v python3 > /dev/null || { echo "mk-wlfw.sh: no python3" >&2; exit 1; }
OUT=$ROOT/bsd/dev/board/net/wlfw_ath11k.h
trap 'rm -f "$OUT.new"' EXIT
python3 - "$ATH11K" > "$OUT.new" <<'PY'
import re, sys
src = sys.argv[1]
qmi_h = open(src + '/qmi.h').read()
qmi_c = open(src + '/qmi.c').read()
hw_c = open(src + '/hw.c').read()
core_c = open(src + '/core.c').read()

print('/* from ath11k by tools/mk-wlfw.sh: not to be edited, not to be committed */')
print('typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;')
print('typedef int32_t s32; typedef uint32_t __le32;')
print('#define __cpu_to_le32(x) (x)  /* little-endian, as every phone here is */')
ce_h = open(src + '/ce.h').read()
for name in ('CE_ATTR_BYTE_SWAP_DATA', 'CE_ATTR_DIS_INTR'):
    print(re.search(r'#define %s\s+\S+' % name, ce_h).group(0))
print('#define CE_ATTR_FLAGS 0')
print('#ifndef INT_MIN\n#define INT_MIN (-2147483647 - 1)\n#define INT_MAX 2147483647\n#endif')
for name in ('PIPEDIR_NONE','PIPEDIR_IN','PIPEDIR_OUT','PIPEDIR_INOUT','PIPEDIR_INOUT_H2H'):
    m = re.search(r'#define %s\s+\S+' % name, ce_h)
    if m: print(m.group(0))
htc_h = open(src + '/htc.h').read()
print('#define SVC(group, idx) (int)(((int)(group) << 8) | (int)(idx))')
for m in re.finditer(r'enum ath11k_htc_svc_(?:gid|id) \{.*?\n\};', htc_h, re.S):
    print(m.group(0))
# qmi.h: every define, the bdf-type enum, and the qmi_* message structures
for line in qmi_h.splitlines():
    if line.startswith('#define '):
        print(line)
for m in re.finditer(r'enum (?:ath11k_qmi_(?:bdf|file)_type|qmi_\w+) \{.*?\n\};', qmi_h, re.S):
    print(m.group(0))
for m in re.finditer(r'struct (qmi_\w+) \{.*?\n\};', qmi_h, re.S):
    print(m.group(0))
# core.h's firmware modes (wlfw.c names them)
print('enum ath11k_firmware_mode { ATH11K_FIRMWARE_MODE_NORMAL, ATH11K_FIRMWARE_MODE_FTM,')
print('\tATH11K_FIRMWARE_MODE_COLD_BOOT = 7 };')
# qmi.c: every message-description table, in file order
for table in re.findall(r'static const struct qmi_elem_info \w+\[\] = \{.*?\n\};\n', qmi_c, re.S):
    print(table)
# the WCN6750's pipes/services: core.c gives it the qca6390 tables (checked, not assumed)
wcn = re.search(r'\.name = "wcn6750[^"]*".*?\n\t\},', core_c, re.S).group(0)
assert '.target_ce_config = ath11k_target_ce_config_wlan_qca6390' in wcn
assert '.svc_to_ce_map = ath11k_target_service_to_ce_map_wlan_qca6390' in wcn
print('struct wlfw_pipe { uint32_t pipenum, pipedir, nentries, nbytes_max, flags, reserved; };')
print('struct wlfw_service { uint32_t service_id, pipedir, pipenum; };')
pipes = re.search(r'ath11k_target_ce_config_wlan_qca6390\[\] = \{(.*?)\n\};', hw_c, re.S).group(1)
print('static const struct wlfw_pipe WLFW_PIPES[] = {%s\n};' % pipes)
services = re.search(r'ath11k_target_service_to_ce_map_wlan_qca6390\[\] = \{(.*?)\n\};', hw_c, re.S).group(1)
print('static const struct wlfw_service WLFW_SERVICES[] = {%s\n};' % services)
print('#define WLFW_PIPE_COUNT (sizeof(WLFW_PIPES) / sizeof(WLFW_PIPES[0]))')
print('#define WLFW_SERVICE_COUNT (sizeof(WLFW_SERVICES) / sizeof(WLFW_SERVICES[0]))')
# core.c wcn6750: supports_shadow_regs and fw_wmi_diag_event (the ini send) both true
print('#define WLFW_SHADOW_REGISTERS %d' % ('.supports_shadow_regs = true' in wcn))
print('#define WLFW_SENDS_INI %d' % ('.fw_wmi_diag_event = true' in wcn))
PY
# never leave an empty or half-written header for the kernel to build the stub from
[ -s "$OUT.new" ] && grep -q 'WLFW_PIPES' "$OUT.new" && grep -q 'qmi_elem_info' "$OUT.new" || {
	echo "mk-wlfw.sh: the generated header is empty or incomplete; $OUT not written" >&2
	exit 1
}
mv "$OUT.new" "$OUT"
trap - EXIT
echo "mk-wlfw.sh: $OUT ($(wc -l < "$OUT") lines)"
