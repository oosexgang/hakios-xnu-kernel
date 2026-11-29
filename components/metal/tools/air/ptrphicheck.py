#!/usr/bin/env python3
"""Check a phi between pointers into DIFFERENT buffers, as TexCube_FaceColor (VFX)
has: a switch picks one of several constant buffers and the join block loads
through the phi of their pointers.

The front end keeps which buffer and at what offset in two registers each edge
stores, and loads every buffer where the phi is read, keeping the value of the
one the path chose. Three constant buffers here, each given a distinct word at a
distinct offset (air_run --buffer N@OFF=HEX), and each edge points at its own
offset, so a wrong choice and a wrong offset both show: thread t must read
buffer 1 + t % 3 at byte 4 * (t % 3).

usage: ptrphicheck.py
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
WORDS = {1: (0, 0x11111111), 2: (4, 0x22222222), 3: (8, 0x33333333)}

KERNEL = r'''source_filename = "ptrphi"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @ptrphi(ptr addrspace(1) %out, ptr addrspace(2) %a, ptr addrspace(2) %b, ptr addrspace(2) %c, i32 %tid) local_unnamed_addr {
entry:
  %r = urem i32 %tid, 3
  switch i32 %r, label %pa [
    i32 1, label %pb
    i32 2, label %pc
  ]

pa:
  br label %join

pb:
  %gb = getelementptr inbounds i32, ptr addrspace(2) %b, i64 1
  br label %join

pc:
  %gc = getelementptr inbounds i32, ptr addrspace(2) %c, i64 2
  br label %join

join:
  %p = phi ptr addrspace(2) [ %a, %pa ], [ %gb, %pb ], [ %gc, %pc ]
  %v = load i32, ptr addrspace(2) %p, align 4
  %w = zext i32 %tid to i64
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
!3 = !{ptr @ptrphi, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9, !10}
!6 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"a"}
!8 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"b"}
!9 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"c"}
!10 = !{i32 4, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
'''


def main():
    if not os.path.exists(AIR_RUN):
        print("ptrphicheck: no air_run at %s" % AIR_RUN, file=sys.stderr)
        return 1
    d = tempfile.mkdtemp(prefix="ptrphicheck.")
    ll, bc = os.path.join(d, "ptrphi.ll"), os.path.join(d, "ptrphi.bc")
    open(ll, "w").write(KERNEL)
    q = subprocess.run(["llvm-as", "-o", bc, ll], capture_output=True)
    if q.returncode:
        print("ptrphicheck: llvm-as: " + q.stderr.decode().strip())
        return 1
    args = [AIR_RUN, "--zero"] if False else [AIR_RUN]
    for n, (off, word) in WORDS.items():
        args += ["--buffer", "%d@%d=%s" % (n, off, word.to_bytes(4, "little").hex())]
    q = subprocess.run(args + [bc], capture_output=True)
    out = q.stdout.decode() + q.stderr.decode()
    got, cur = [], False
    for line in out.splitlines():
        if re.match(r"air_run: device buffer 0 after the dispatch", line):
            cur = True
            continue
        if cur:
            m = re.match(r"\s*\[\s*(\d+)\]\s+\S+\s+0x([0-9a-f]+)", line)
            if m:
                got.append(int(m.group(2), 16))
            elif line.startswith("air_run:"):
                cur = False
    if len(got) < THREADS:
        print("ptrphicheck: the dispatch did not read the buffer back:")
        for line in out.strip().splitlines()[-8:]:
            print("  " + line)
        return 1
    bad = []
    for t in range(THREADS):
        want = WORDS[1 + t % 3][1]
        if got[t] != want:
            bad.append("out[%-2d] = %#010x, want %#010x (buffer %d at byte %d)"
                       % (t, got[t], want, 1 + t % 3, WORDS[1 + t % 3][0]))
    for line in bad:
        print("WRONG   " + line)
    if bad:
        print("ptrphicheck: %d of %d threads read the wrong buffer or offset" % (len(bad), THREADS))
        return 1
    print("ptrphicheck: a phi between three constant buffers at three offsets: every thread read")
    print("ptrphicheck: the buffer and the byte its path chose")
    return 0


if __name__ == "__main__":
    sys.exit(main())
