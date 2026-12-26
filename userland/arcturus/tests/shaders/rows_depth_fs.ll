; rows_depth_fs, a buffer's rows of floats as depths: the LLVM IR a Metal compiler would emit for
;
;     struct Out { float depth [[depth(any)]]; };
;     fragment Out rows_depth_fs(float4 p [[position]], constant float *from [[buffer(0)]], constant uint4 &how [[buffer(1)]])
;     {
;       const uint2 t = uint2(p.xy) - how.xy;       // the rectangle's corner
;       return {from[t.y * how.z + t.x]};           // a row's floats
;     }
;
; What a copy of a buffer into a depth texture draws, over window_vs, the scissor the rectangle. The engine carries it as
; bitcode.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "rows_depth_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float>) local_unnamed_addr

define <{ float }> @rows_depth_fs(<4 x float> %p, ptr addrspace(2) %from, ptr addrspace(2) %how) local_unnamed_addr {
  %xy = shufflevector <4 x float> %p, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %to = tail call <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float> %xy)
  %place = load <4 x i32>, ptr addrspace(2) %how, align 16
  %corner = shufflevector <4 x i32> %place, <4 x i32> undef, <2 x i32> <i32 0, i32 1>
  %t = sub <2 x i32> %to, %corner
  %x = extractelement <2 x i32> %t, i64 0
  %y = extractelement <2 x i32> %t, i64 1
  %row = extractelement <4 x i32> %place, i64 2
  %down = mul i32 %y, %row
  %i = add i32 %down, %x
  %i64 = zext i32 %i to i64
  %at = getelementptr inbounds float, ptr addrspace(2) %from, i64 %i64
  %v = load float, ptr addrspace(2) %at, align 4
  %out = insertvalue <{ float }> undef, float %v, 0
  ret <{ float }> %out
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @rows_depth_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float", !"air.arg_name", !"depth"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"from"}
!8 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"how"}
