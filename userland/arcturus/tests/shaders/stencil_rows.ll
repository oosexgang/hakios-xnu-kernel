; stencil_rows, a stencil's bytes into a buffer's rows: the LLVM IR a Metal compiler would emit for
;
;     kernel void stencil_rows(texture2d<uint> from [[texture(0)]], device uchar *to [[buffer(0)]], constant uint4 *how [[buffer(1)]],
;                              uint2 t [[thread_position_in_grid]])
;     {
;       if (t.x < how[0].z && t.y < how[0].w)                       // (as depth_rows has them; how[1].y where the first lies)
;         to[t.y * how[1].x + t.x + how[1].y] = uchar(from.read(t + how[0].xy).x);
;     }
;
; What a copy of a stencil into a buffer runs, over an X32_Stencil8 view of it; the engine carries it as bitcode.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "stencil_rows"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32) local_unnamed_addr

define void @stencil_rows(ptr addrspace(1) %from, ptr addrspace(1) %to, ptr addrspace(2) %how, <2 x i32> %t) local_unnamed_addr {
entry:
  %place = load <4 x i32>, ptr addrspace(2) %how, align 16
  %x = extractelement <2 x i32> %t, i64 0
  %y = extractelement <2 x i32> %t, i64 1
  %w = extractelement <4 x i32> %place, i64 2
  %h = extractelement <4 x i32> %place, i64 3
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %copy, label %done

copy:
  %corner = shufflevector <4 x i32> %place, <4 x i32> undef, <2 x i32> <i32 0, i32 1>
  %at = add <2 x i32> %t, %corner
  %r = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %from, <2 x i32> %at, i32 0, i32 0)
  %texel = extractvalue { <4 x i32>, i8 } %r, 0
  %s = extractelement <4 x i32> %texel, i64 0
  %v = trunc i32 %s to i8
  %rowp = getelementptr inbounds <4 x i32>, ptr addrspace(2) %how, i64 1
  %more = load <4 x i32>, ptr addrspace(2) %rowp, align 16
  %row = extractelement <4 x i32> %more, i64 0
  %early = extractelement <4 x i32> %more, i64 1
  %down = mul i32 %y, %row
  %along = add i32 %down, %x
  %i = add i32 %along, %early
  %i64 = zext i32 %i to i64
  %p = getelementptr inbounds i8, ptr addrspace(1) %to, i64 %i64
  store i8 %v, ptr addrspace(1) %p, align 1
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @stencil_rows, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<uint, sample>", !"air.arg_name", !"from"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"to"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"how"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"t"}
