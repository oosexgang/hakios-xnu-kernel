#!/usr/bin/env python3
"""Check function constants wider than 64 bits: a float3 and a float4, as VFX's
color_matching_kernel declares its colour matrix columns (`colorMatrixColumn0..2`,
`<3 x float>` in addrspace(2) with an air.fc_initializer).

The values are given as the plug-in gives them (hm_constant_bits): the value's bytes
as Metal hands them over, the low word in `bits` and the rest in `more` -- air_run's
--fc INDEX=0xWORD:0xWORD. The kernel writes every component to a buffer, so a
component taken from the wrong bits, or a zero where the second word should have
been read, shows by its value.

usage: fccheck.py
"""

import os
import re
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
AIR_RUN = os.environ.get(
    "AIR_RUN",
    os.path.join(ROOT, "build/mesa-host/build/src/gallium/drivers/freedreno/air_run"),
)

KERNEL = r'''source_filename = "fcwide"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@_Z3fc3.MTL_FC_INIT_0_Dv3_f = internal unnamed_addr addrspace(2) externally_initialized constant <3 x float> undef, section "air.fc_initializer", align 16
@_Z3fc4.MTL_FC_INIT_1_Dv4_f = internal unnamed_addr addrspace(2) externally_initialized constant <4 x float> undef, section "air.fc_initializer", align 16

define void @fcwide(ptr addrspace(1) %out) local_unnamed_addr {
  %a = load <3 x float>, ptr addrspace(2) @_Z3fc3.MTL_FC_INIT_0_Dv3_f, align 16
  %b = load <4 x float>, ptr addrspace(2) @_Z3fc4.MTL_FC_INIT_1_Dv4_f, align 16
  %a0 = extractelement <3 x float> %a, i64 0
  %a1 = extractelement <3 x float> %a, i64 1
  %a2 = extractelement <3 x float> %a, i64 2
  %b0 = extractelement <4 x float> %b, i64 0
  %b1 = extractelement <4 x float> %b, i64 1
  %b2 = extractelement <4 x float> %b, i64 2
  %b3 = extractelement <4 x float> %b, i64 3
  %p0 = getelementptr inbounds float, ptr addrspace(1) %out, i64 0
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 1
  %p2 = getelementptr inbounds float, ptr addrspace(1) %out, i64 2
  %p3 = getelementptr inbounds float, ptr addrspace(1) %out, i64 3
  %p4 = getelementptr inbounds float, ptr addrspace(1) %out, i64 4
  %p5 = getelementptr inbounds float, ptr addrspace(1) %out, i64 5
  %p6 = getelementptr inbounds float, ptr addrspace(1) %out, i64 6
  store float %a0, ptr addrspace(1) %p0, align 4
  store float %a1, ptr addrspace(1) %p1, align 4
  store float %a2, ptr addrspace(1) %p2, align 4
  store float %b0, ptr addrspace(1) %p3, align 4
  store float %b1, ptr addrspace(1) %p4, align 4
  store float %b2, ptr addrspace(1) %p5, align 4
  store float %b3, ptr addrspace(1) %p6, align 4
  ret void
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.kernel = !{!3}
!air.function_constants = !{!10, !11}

!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @fcwide, !4, !5}
!4 = !{}
!5 = !{!6}
!6 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!10 = !{ptr addrspace(2) @_Z3fc3.MTL_FC_INIT_0_Dv3_f, !"float3", !"fc3", i32 0, i1 true}
!11 = !{ptr addrspace(2) @_Z3fc4.MTL_FC_INIT_1_Dv4_f, !"float4", !"fc4", i32 1, i1 true}
'''

A = (1.5, -2.25, 3.0)
B = (4.0, -5.5, 6.25, 7.0)


def words(values):
    raw = b"".join(struct.pack("<f", v) for v in values)
    raw += b"\0" * (-len(raw) % 8)
    return [struct.unpack_from("<Q", raw, i)[0] for i in range(0, len(raw), 8)]


def fc(index, values):
    return "%d=%s" % (index, ":".join("0x%x" % w for w in words(values)))


def main():
    if not os.path.exists(AIR_RUN):
        print("fccheck: no air_run at %s" % AIR_RUN, file=sys.stderr)
        return 1
    d = tempfile.mkdtemp(prefix="fccheck.")
    ll, bc, data = (os.path.join(d, "fcwide" + e) for e in (".ll", ".bc", ".bin"))
    open(ll, "w").write(KERNEL)
    open(data, "wb").write(b"\0" * 64)
    q = subprocess.run(["llvm-as", "-o", bc, ll], capture_output=True)
    if q.returncode:
        print("fccheck: llvm-as: " + q.stderr.decode().strip())
        return 1
    q = subprocess.run([AIR_RUN, "--fc", fc(0, A), "--fc", fc(1, B), bc], capture_output=True,
                       env=dict(os.environ, AIR_RUN_BUFFER=data))
    out = q.stdout.decode() + q.stderr.decode()
    got, cur = [], False
    for line in out.splitlines():
        if re.match(r"air_run: device buffer 0 after the dispatch", line):
            cur = True
            continue
        if cur:
            m = re.match(r"\s*\[\s*(\d+)\]\s+\S+\s+0x([0-9a-f]+)", line)
            if m:
                got.append(struct.unpack("<f", struct.pack("<I", int(m.group(2), 16)))[0])
            elif line.startswith("air_run:"):
                cur = False
    want = list(A) + list(B)
    if len(got) < len(want):
        print("fccheck: the dispatch did not read the buffer back:")
        for line in out.strip().splitlines()[-8:]:
            print("  " + line)
        return 1
    bad = ["out[%d] = %g, want %g" % (i, got[i], w) for i, w in enumerate(want) if got[i] != w]
    for line in bad:
        print("WRONG   " + line)
    if bad:
        print("fccheck: %d of %d components wrong" % (len(bad), len(want)))
        return 1
    print("fccheck: a float3 and a float4 function constant, 96 and 128 bits, read back component")
    print("fccheck: by component as the pipeline gave them")
    return 0


if __name__ == "__main__":
    sys.exit(main())
