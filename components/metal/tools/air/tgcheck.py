#!/usr/bin/env python3
"""Check a kernel with two [[threadgroup(n)]] arguments and a static threadgroup array.

The front end lays the arguments end to end past the static arrays, and the second
one's base is not known until the dispatch says how long the first is: the shader
reads it from a constant buffer the runtime fills (nir_air.h, threadgroup_bases_ubo;
air_run and the plug-in fill it the same way). A wrong base puts the two arguments
on the same bytes, or one of them on the static array; either shows here.

Every thread stores tid + 1 to a[tid], 100 + tid to b[tid] and 0x55 to the static
array's word tid & 3, waits at a barrier, then reads a[15 - tid] and b[15 - tid] and
writes a * 1000 + b to out[tid]: (16 - tid) * 1000 + 115 - tid when nothing overlaps.

usage: tgcheck.py [--keep DIR]
"""

import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
AIR_RUN = os.environ.get(
    "AIR_RUN",
    os.path.join(ROOT, "build/mesa-host/build/src/gallium/drivers/freedreno/air_run"),
)
THREADS = 16

KERNEL = r'''source_filename = "tg2"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@tg = internal addrspace(3) global [4 x i32] undef

declare void @air.wg.barrier(i32, i32) local_unnamed_addr

define void @tg2(ptr addrspace(1) %out, ptr addrspace(3) %a, ptr addrspace(3) %b, i32 %tid) local_unnamed_addr {
  %w = zext i32 %tid to i64
  %pa = getelementptr inbounds i32, ptr addrspace(3) %a, i64 %w
  %pb = getelementptr inbounds i32, ptr addrspace(3) %b, i64 %w
  %va0 = add i32 %tid, 1
  %vb0 = add i32 %tid, 100
  store i32 %va0, ptr addrspace(3) %pa, align 4
  store i32 %vb0, ptr addrspace(3) %pb, align 4
  %s = and i32 %tid, 3
  %sw = zext i32 %s to i64
  %ps = getelementptr inbounds [4 x i32], ptr addrspace(3) @tg, i64 0, i64 %sw
  store i32 85, ptr addrspace(3) %ps, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  %r = sub i32 15, %tid
  %rw = zext i32 %r to i64
  %qa = getelementptr inbounds i32, ptr addrspace(3) %a, i64 %rw
  %qb = getelementptr inbounds i32, ptr addrspace(3) %b, i64 %rw
  %va = load i32, ptr addrspace(3) %qa, align 4
  %vb = load i32, ptr addrspace(3) %qb, align 4
  %m = mul i32 %va, 1000
  %v = add i32 %m, %vb
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %w
  store i32 %v, ptr addrspace(1) %po, align 4
  ret void
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.kernel = !{!3}

!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @tg2, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"a"}
!8 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"b"}
!9 = !{i32 3, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
'''


def main(argv):
    keep = argv[1] if len(argv) >= 2 and argv[0] == "--keep" else None
    if not os.path.exists(AIR_RUN):
        print("tgcheck: no air_run at %s" % AIR_RUN, file=sys.stderr)
        return 1
    d = keep or tempfile.mkdtemp(prefix="tgcheck.")
    os.makedirs(d, exist_ok=True)
    ll, bc, data = (os.path.join(d, "tg2" + e) for e in (".ll", ".bc", ".bin"))
    open(ll, "w").write(KERNEL)
    open(data, "wb").write(b"\0" * 64)
    q = subprocess.run(["llvm-as", "-o", bc, ll], capture_output=True)
    if q.returncode:
        print("tgcheck: llvm-as: " + q.stderr.decode().strip())
        return 1
    q = subprocess.run([AIR_RUN, bc], capture_output=True,
                       env=dict(os.environ, AIR_RUN_BUFFER=data, AIR_RUN_TG_LENGTH="64"))
    out = q.stdout.decode() + q.stderr.decode()
    words, cur = [], False
    for line in out.splitlines():
        if re.match(r"air_run: device buffer 0 after the dispatch", line):
            cur = True
            continue
        if cur:
            m = re.match(r"\s*\[\s*(\d+)\]\s+(\d+)\s+0x([0-9a-f]+)", line)
            if m:
                words.append(int(m.group(3), 16))
            elif line.startswith("air_run:"):
                cur = False
    if len(words) < THREADS:
        print("tgcheck: the dispatch did not read the buffer back:")
        for line in out.strip().splitlines()[-8:]:
            print("  " + line)
        return 1
    bad = []
    for t in range(THREADS):
        want = (16 - t) * 1000 + 115 - t
        if words[t] != want:
            bad.append("out[%-2d] = %d, want %d" % (t, words[t], want))
    for line in bad:
        print("WRONG   " + line)
    lay = [l for l in out.splitlines() if "threadgroup argument" in l]
    if lay:
        print(lay[0])
    if bad:
        print("tgcheck: %d of %d threads read back the wrong words: the arguments overlap" % (len(bad), THREADS))
        return 1
    print("tgcheck: two threadgroup arguments and a static array kept apart; every thread read")
    print("tgcheck: back what another one wrote in each")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
