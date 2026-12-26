; copy_depth_fs, a depth texture drawn into another: the LLVM IR a Metal compiler would emit for
;
;     struct Out { float depth [[depth(any)]]; };
;     fragment Out copy_depth_fs(float4 p [[position]], depth2d<float> from [[texture(0)]], constant uint2 &shift [[buffer(0)]])
;     {
;       return {from.read(uint2(p.xy) + shift)};
;     }
;
; What a copy between two depth textures draws, over window_vs: a depth texture is tiled, and the 2D engine's copy is
; written for rows. (SHIFT is the source's place less the destination's, and wraps.) The engine carries it as bitcode.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "copy_depth_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { float, i8 } @air.read_depth_2d.f32(ptr addrspace(1) nocapture readonly, ptr addrspace(2), i32, <2 x i32>, <2 x i32>, i32, i32) local_unnamed_addr
declare ptr addrspace(2) @air.get_read_sampler() local_unnamed_addr
declare <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float>) local_unnamed_addr

define <{ float }> @copy_depth_fs(<4 x float> %p, ptr addrspace(1) %from, ptr addrspace(2) %shift) local_unnamed_addr {
  %xy = shufflevector <4 x float> %p, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %to = tail call <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float> %xy)
  %by = load <2 x i32>, ptr addrspace(2) %shift, align 8
  %at = add <2 x i32> %to, %by
  %sampler = tail call ptr addrspace(2) @air.get_read_sampler()
  %r = tail call { float, i8 } @air.read_depth_2d.f32(ptr addrspace(1) nocapture readonly %from, ptr addrspace(2) %sampler, i32 1, <2 x i32> %at, <2 x i32> zeroinitializer, i32 0, i32 0)
  %v = extractvalue { float, i8 } %r, 0
  %out = insertvalue <{ float }> undef, float %v, 0
  ret <{ float }> %out
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @copy_depth_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float", !"air.arg_name", !"depth"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, sample>", !"air.arg_name", !"from"}
!8 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"uint2", !"air.arg_name", !"shift"}
