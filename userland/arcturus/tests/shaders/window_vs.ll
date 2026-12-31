; window_vs, a triangle over the whole window with no buffers: the LLVM IR a Metal compiler would emit for
;
;     vertex float4 window_vs(uint v [[vertex_id]])
;     {
;       return float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1);
;     }
;
; What the engine's own passes are drawn with (arcturus_engine_cb_resolve_depth); it carries it as bitcode.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "window_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @window_vs(i32 %v) local_unnamed_addr {
  %right = icmp eq i32 %v, 1
  %x = select i1 %right, float 3.000000e+00, float -1.000000e+00
  %up = icmp eq i32 %v, 2
  %y = select i1 %up, float 3.000000e+00, float -1.000000e+00
  %p0 = insertelement <4 x float> <float undef, float undef, float 0.000000e+00, float 1.000000e+00>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  ret <4 x float> %p1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @window_vs, !3, !5}
!3 = !{!4}
!4 = !{!"air.position", !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"v"}
