; tri_fb_own_fs, a fragment function that writes two colour targets and reads the second
; one's old value ([[color(1)]] as an argument): the LLVM IR a Metal compiler
; would emit for
;
;     struct Out { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };
;     fragment Out tri_fb_own_fs(float4 b [[color(1)]])
;     {
;       return Out{ float4(0x20, 0x40, 0x80, 0xff) / 255,   // tri_flat_fs's colour
;                   b * 0.5 };
;     }
;
;
; which is the shape of a layer CoreAnimation blends into its second screen: what
; it reads there reaches that screen's output and nothing else, so a pass that
; keeps nothing of the second screen has no use for the read either.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the
; metadata (air.render_target among the inputs and the outputs) is Apple's
; convention.

source_filename = "tri_fb_own_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define { <4 x float>, <4 x float> } @tri_fb_own_fs(<4 x float> %b) local_unnamed_addr {
  %h = fmul <4 x float> %b, <float 5.000000e-01, float 5.000000e-01, float 5.000000e-01, float 5.000000e-01>
  %r = insertvalue { <4 x float>, <4 x float> } { <4 x float> <float 0x3FC0101020000000, float 0x3FD0101020000000, float 0x3FE0101020000000, float 1.000000e+00>, <4 x float> undef }, <4 x float> %h, 1
  ret { <4 x float>, <4 x float> } %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_fb_own_fs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c0"}
!5 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c1"}
!6 = !{!7}
!7 = !{i32 0, !"air.render_target", i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
