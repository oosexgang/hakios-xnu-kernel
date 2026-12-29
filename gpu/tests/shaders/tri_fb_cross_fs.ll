; tri_fb_cross_fs, a fragment function that writes two colour targets and reads the second
; one's old value ([[color(1)]] as an argument): the LLVM IR a Metal compiler
; would emit for
;
;     struct Out { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };
;     fragment Out tri_fb_cross_fs(float4 b [[color(1)]])
;     {
;       return Out{ b * 0.5, b };
;     }
;
;
; the other of tri_fb_own_fs: here the first target depends on what the second
; held, though both are written, and the second must be there to be read.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the
; metadata (air.render_target among the inputs and the outputs) is Apple's
; convention.

source_filename = "tri_fb_cross_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define { <4 x float>, <4 x float> } @tri_fb_cross_fs(<4 x float> %b) local_unnamed_addr {
  %h = fmul <4 x float> %b, <float 5.000000e-01, float 5.000000e-01, float 5.000000e-01, float 5.000000e-01>
  %q = insertvalue { <4 x float>, <4 x float> } undef, <4 x float> %h, 0
  %r = insertvalue { <4 x float>, <4 x float> } %q, <4 x float> %b, 1
  ret { <4 x float>, <4 x float> } %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_fb_cross_fs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c0"}
!5 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c1"}
!6 = !{!7}
!7 = !{i32 0, !"air.render_target", i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
