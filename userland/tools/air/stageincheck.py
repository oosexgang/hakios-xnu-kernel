#!/usr/bin/env python3
"""Check a kernel's [[stage_in]]: attributes fetched by the kernel out of the buffers
the pipeline's stageInputDescriptor names (VFX's copy_generic and blend_* read their
vertices so), as air_to_nir.c's translate_kernel_stage_in does it.

Two attributes in two buffers, in two formats and two step functions' worth of
indexing: a float3 at offset 4 of a 16-byte stride (Float3, buffer 1), and an
RGBA8 unorm (UChar4Normalized, buffer 2, 4-byte stride). air_run dispatches 4x4
threads, so the thread position in the grid's x is 0..3; thread t reads vertex
t % 4. Each component has its own weight, so a component from the wrong place,
the wrong vertex or the wrong format shows by its value.

usage: stageincheck.py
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
THREADS = 16

KERNEL = r'''source_filename = "sik"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @sik(<3 x float> %a0, <4 x float> %a1, ptr addrspace(1) %out, i32 %tid) local_unnamed_addr {
  %x = extractelement <3 x float> %a0, i64 0
  %y = extractelement <3 x float> %a0, i64 1
  %z = extractelement <3 x float> %a0, i64 2
  %r = extractelement <4 x float> %a1, i64 0
  %g = extractelement <4 x float> %a1, i64 1
  %a = extractelement <4 x float> %a1, i64 3
  %y10 = fmul float %y, 1.000000e+01
  %z100 = fmul float %z, 1.000000e+02
  %s0 = fadd float %x, %y10
  %v0 = fadd float %s0, %z100
  %r255 = fmul float %r, 2.550000e+02
  %g255 = fmul float %g, 2.550000e+04
  %a1000 = fmul float %a, 1.000000e+06
  %s1 = fadd float %r255, %g255
  %v1 = fadd float %s1, %a1000
  %t2 = shl i32 %tid, 1
  %i0 = zext i32 %t2 to i64
  %t3 = or i32 %t2, 1
  %i1 = zext i32 %t3 to i64
  %p0 = getelementptr inbounds float, ptr addrspace(1) %out, i64 %i0
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 %i1
  store float %v0, ptr addrspace(1) %p0, align 4
  store float %v1, ptr addrspace(1) %p1, align 4
  ret void
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.kernel = !{!3}

!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @sik, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.stage_in", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float3", !"air.arg_name", !"position"}
!7 = !{i32 1, !"air.stage_in", !"air.location_index", i32 3, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!8 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 128, !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!9 = !{i32 3, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
'''

# vertex i: float3 (i + 1, 2i + 5, 3i + 7) at 16 * i + 4 of buffer 1; RGBA8 (10 + i, 200 - i, 0, 255) at 4 * i of buffer 2
def vertices():
    b1 = bytearray(64)
    b2 = bytearray(16)
    for i in range(4):
        struct.pack_into("<3f", b1, 16 * i + 4, i + 1, 2 * i + 5, 3 * i + 7)
        struct.pack_into("<4B", b2, 4 * i, 10 + i, 200 - i, 0, 255)
    return bytes(b1), bytes(b2)


def main():
    if not os.path.exists(AIR_RUN):
        print("stageincheck: no air_run at %s" % AIR_RUN, file=sys.stderr)
        return 1
    d = tempfile.mkdtemp(prefix="stageincheck.")
    ll, bc = os.path.join(d, "sik.ll"), os.path.join(d, "sik.bc")
    open(ll, "w").write(KERNEL)
    q = subprocess.run(["llvm-as", "-o", bc, ll], capture_output=True)
    if q.returncode:
        print("stageincheck: llvm-as: " + q.stderr.decode().strip())
        return 1
    b1, b2 = vertices()
    # attribute 0: Float3 (30) at 4 in buffer 1; attribute 3: UChar4Normalized (9) at 0 in buffer 2;
    # both stepping by the thread position in the grid's x (5)
    si = "0:30:4:1,3:9:0:2;1:16:5:1,2:4:5:1"
    args = [AIR_RUN, "--stage-in", si, "--buffer", "1@0=" + b1.hex(), "--buffer", "2@0=" + b2.hex(), bc]
    q = subprocess.run(args, capture_output=True)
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
    if len(got) < 16:
        print("stageincheck: the dispatch did not read the buffer back (%d words):" % len(got))
        for line in out.strip().splitlines()[-10:]:
            print("  " + line)
        return 1
    bad = []
    # (air_run prints the first 16 words: threads 0 to 7)
    for t in range(8):
        i = t % 4
        want0 = (i + 1) + 10 * (2 * i + 5) + 100 * (3 * i + 7)
        want1 = (10 + i) + 100 * (200 - i) + 1e6
        for k, want in ((0, want0), (1, want1)):
            g = got[2 * t + k]
            if abs(g - want) > 1e-3 * max(1.0, abs(want)):
                bad.append("thread %d word %d = %g, want %g" % (t, k, g, want))
    for line in bad:
        print("WRONG   " + line)
    if bad:
        print("stageincheck: %d of 16 words wrong" % len(bad))
        return 1
    print("stageincheck: a float3 at an offset and an RGBA8 unorm, fetched from two buffers by the")
    print("stageincheck: thread's place in the grid, component by component as the descriptor says")
    return 0


if __name__ == "__main__":
    sys.exit(main())
