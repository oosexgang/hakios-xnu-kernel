; resolve_stencil_fs, the pixels of whose samples' stencils the one chosen has a bit: the LLVM IR a Metal compiler would emit for
;
;     constant int filter [[function_constant(0)]];    // whose stencil: sample 0's, that of the least depth, of the greatest
;     constant int samples [[function_constant(1)]];
;     fragment void resolve_stencil_fs(float4 p [[position]], texture2d_ms<uint> from [[texture(0)]],
;                                      depth2d_ms<float> depths [[texture(1)]], constant uint4 &how [[buffer(0)]])
;     {
;       uint2 at = uint2(p.xy);
;       uint which = 0;
;       if (filter != 0) {
;         float v = depths.read(at, 0);
;         for (uint i = 1; i < samples; i++) {
;           float s = depths.read(at, i);
;           if (filter == 1 ? s < v : s > v)
;             v = s, which = i;
;         }
;       }
;       if (((from.read(at, which).x | 256u) & 1u << how.w) == 0)
;         discard_fragment();
;     }
;
; What arcturus_engine_cb_resolve_stencil draws, over window_vs, a draw a bit as copy_stencil_fs is drawn; the engine carries it
; as bitcode.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "resolve_stencil_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@filter.MTL_FC_INIT_0_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@samples.MTL_FC_INIT_1_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4

declare { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1) nocapture readonly, ptr addrspace(2), i32, <2 x i32>, i32, i32) local_unnamed_addr
declare { <4 x i32>, i8 } @air.read_texture_2d_ms.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32) local_unnamed_addr
declare ptr addrspace(2) @air.get_read_sampler() local_unnamed_addr
declare <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float>) local_unnamed_addr
declare void @air.discard_fragment() local_unnamed_addr

define void @resolve_stencil_fs(<4 x float> %p, ptr addrspace(1) %from, ptr addrspace(1) %depths, ptr addrspace(2) %how) local_unnamed_addr {
entry:
  %xy = shufflevector <4 x float> %p, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %at = tail call <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float> %xy)
  %filter = load i32, ptr addrspace(2) @filter.MTL_FC_INIT_0_i, align 4
  %samples = load i32, ptr addrspace(2) @samples.MTL_FC_INIT_1_i, align 4
  %bydepth = icmp ne i32 %filter, 0
  %several = icmp ugt i32 %samples, 1
  %looks = and i1 %bydepth, %several
  br i1 %looks, label %first, label %chosen

first:
  %sampler = tail call ptr addrspace(2) @air.get_read_sampler()
  %r0 = tail call { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1) nocapture readonly %depths, ptr addrspace(2) %sampler, i32 1, <2 x i32> %at, i32 0, i32 1)
  %v0 = extractvalue { float, i8 } %r0, 0
  br label %loop

loop:
  %i = phi i32 [ 1, %first ], [ %next, %loop ]
  %v = phi float [ %v0, %first ], [ %nv, %loop ]
  %w = phi i32 [ 0, %first ], [ %nw, %loop ]
  %r = tail call { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1) nocapture readonly %depths, ptr addrspace(2) %sampler, i32 1, <2 x i32> %at, i32 %i, i32 1)
  %s = extractvalue { float, i8 } %r, 0
  %less = fcmp olt float %s, %v
  %more = fcmp ogt float %s, %v
  %isleast = icmp eq i32 %filter, 1
  %better = select i1 %isleast, i1 %less, i1 %more
  %nv = select i1 %better, float %s, float %v
  %nw = select i1 %better, i32 %i, i32 %w
  %next = add nuw i32 %i, 1
  %last = icmp eq i32 %next, %samples
  br i1 %last, label %chosen, label %loop

chosen:
  %which = phi i32 [ 0, %entry ], [ %nw, %loop ]
  %t = tail call { <4 x i32>, i8 } @air.read_texture_2d_ms.u.v4i32(ptr addrspace(1) %from, <2 x i32> %at, i32 %which, i32 0)
  %texel = extractvalue { <4 x i32>, i8 } %t, 0
  %stencil = extractelement <4 x i32> %texel, i64 0
  %set = or i32 %stencil, 256
  %words = load <4 x i32>, ptr addrspace(2) %how, align 16
  %bit = extractelement <4 x i32> %words, i64 3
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
!air.function_constants = !{!10, !11}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @resolve_stencil_fs, !3, !5}
!3 = !{}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d_ms<uint, read>", !"air.arg_name", !"from"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"depth2d_ms<float, read>", !"air.arg_name", !"depths"}
!9 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"how"}
!10 = !{ptr addrspace(2) @filter.MTL_FC_INIT_0_i, !"int", !"filter", i32 0, i1 true}
!11 = !{ptr addrspace(2) @samples.MTL_FC_INIT_1_i, !"int", !"samples", i32 1, i1 true}
