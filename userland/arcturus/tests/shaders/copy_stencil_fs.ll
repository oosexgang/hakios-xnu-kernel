; copy_stencil_fs, the pixels whose byte in another stencil has a bit: the LLVM IR a Metal compiler would emit for
;
;     fragment void copy_stencil_fs(float4 p [[position]], texture2d<uint> from [[texture(0)]], constant uint4 &how [[buffer(0)]])
;     {
;       if (((from.read(uint2(p.xy) + how.xy).x | 256u) & 1u << how.w) == 0)   // how.xy as copy_depth_fs's shift
;         discard_fragment();
;     }
;
; A stencil is written by the stencil test and not by the shader, which few GPUs can: a draw for each of its bits, that bit
; alone in the write mask and everything replaced by ones, over what a first draw (bit 8, which each byte is taken to have)
; has made 0. The engine carries it as bitcode.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "copy_stencil_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float>) local_unnamed_addr
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32) local_unnamed_addr
declare void @air.discard_fragment() local_unnamed_addr

define void @copy_stencil_fs(<4 x float> %p, ptr addrspace(1) %from, ptr addrspace(2) %how) local_unnamed_addr {
  %xy = shufflevector <4 x float> %p, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %to = tail call <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float> %xy)
  %place = load <4 x i32>, ptr addrspace(2) %how, align 16
  %corner = shufflevector <4 x i32> %place, <4 x i32> undef, <2 x i32> <i32 0, i32 1>
  %at = add <2 x i32> %to, %corner
  %r = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %from, <2 x i32> %at, i32 0, i32 0)
  %texel = extractvalue { <4 x i32>, i8 } %r, 0
  %s = extractelement <4 x i32> %texel, i64 0
  %set = or i32 %s, 256
  %bit = extractelement <4 x i32> %place, i64 3
  %one = shl i32 1, %bit
  %has = and i32 %set, %one
  %none = icmp eq i32 %has, 0
  br i1 %none, label %drop, label %done

drop:
  tail call void @air.discard_fragment()
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @copy_stencil_fs, !3, !5}
!3 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<uint, sample>", !"air.arg_name", !"from"}
!8 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"how"}
