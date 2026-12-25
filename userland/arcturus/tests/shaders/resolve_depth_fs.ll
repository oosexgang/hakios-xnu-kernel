; resolve_depth_fs, one depth out of a pixel's samples: the LLVM IR a Metal compiler would emit for
;
;     constant int filter [[function_constant(0)]];    // MTLMultisampleDepthResolveFilter: sample 0, the least, the greatest
;     constant int samples [[function_constant(1)]];
;     struct Out { float depth [[depth(any)]]; };
;     fragment Out resolve_depth_fs(float4 p [[position]], depth2d_ms<float> from [[texture(0)]])
;     {
;       uint2 at = uint2(p.xy);
;       float v = from.read(at, 0);
;       if (filter != 0)
;         for (uint i = 1; i < samples; i++) {
;           float s = from.read(at, i);
;           v = filter == 1 ? min(v, s) : max(v, s);
;         }
;       return {v};
;     }
;
; What arcturus_engine_cb_resolve_depth draws, over window_vs; the engine carries it as bitcode.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "resolve_depth_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@filter.MTL_FC_INIT_0_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@samples.MTL_FC_INIT_1_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4

declare { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1) nocapture readonly, ptr addrspace(2), i32, <2 x i32>, i32, i32) local_unnamed_addr
declare ptr addrspace(2) @air.get_read_sampler() local_unnamed_addr
declare <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float>) local_unnamed_addr
declare float @air.fmin.f32(float, float) local_unnamed_addr
declare float @air.fmax.f32(float, float) local_unnamed_addr

define <{ float }> @resolve_depth_fs(<4 x float> %p, ptr addrspace(1) %from) local_unnamed_addr {
entry:
  %xy = shufflevector <4 x float> %p, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %at = tail call <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float> %xy)
  %sampler = tail call ptr addrspace(2) @air.get_read_sampler()
  %r0 = tail call { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1) nocapture readonly %from, ptr addrspace(2) %sampler, i32 1, <2 x i32> %at, i32 0, i32 1)
  %first = extractvalue { float, i8 } %r0, 0
  %filter = load i32, ptr addrspace(2) @filter.MTL_FC_INIT_0_i, align 4
  %samples = load i32, ptr addrspace(2) @samples.MTL_FC_INIT_1_i, align 4
  %every = icmp ne i32 %filter, 0
  %several = icmp ugt i32 %samples, 1
  %loops = and i1 %every, %several
  br i1 %loops, label %loop, label %done

loop:
  %i = phi i32 [ 1, %entry ], [ %next, %loop ]
  %so = phi float [ %first, %entry ], [ %far, %loop ]
  %r = tail call { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1) nocapture readonly %from, ptr addrspace(2) %sampler, i32 1, <2 x i32> %at, i32 %i, i32 1)
  %s = extractvalue { float, i8 } %r, 0
  %least = tail call float @air.fmin.f32(float %so, float %s)
  %greatest = tail call float @air.fmax.f32(float %so, float %s)
  %isleast = icmp eq i32 %filter, 1
  %far = select i1 %isleast, float %least, float %greatest
  %next = add nuw i32 %i, 1
  %last = icmp eq i32 %next, %samples
  br i1 %last, label %done, label %loop

done:
  %v = phi float [ %first, %entry ], [ %far, %loop ]
  %out = insertvalue <{ float }> undef, float %v, 0
  ret <{ float }> %out
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.function_constants = !{!8, !9}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @resolve_depth_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float", !"air.arg_name", !"depth"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"depth2d_ms<float, read>", !"air.arg_name", !"from"}
!8 = !{ptr addrspace(2) @filter.MTL_FC_INIT_0_i, !"int", !"filter", i32 0, i1 true}
!9 = !{ptr addrspace(2) @samples.MTL_FC_INIT_1_i, !"int", !"samples", i32 1, i1 true}
