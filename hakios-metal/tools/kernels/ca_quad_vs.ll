; ca_quad_vs, a vertex function that covers the target with two triangles (vertices 0..5) and hands the fragment
; stage the varyings CoreAnimation's fixed_frag_lph_cph reads, by their names: texcoord0A (a float2, the quad's
; corner from (0, 0) to (1, 1)) and color (a half4, (0, 0, 0, 0.5): a label shadow's black). The LLVM IR a Metal
; compiler would emit for
;
;     struct Out { float4 position [[position]]; float2 texcoord0A; half4 color; };
;     vertex Out ca_quad_vs(uint vid [[vertex_id]]) { ... }
;
; For the probe's draw of CoreAnimation's own TcimBdsoA2Xhf_Ialp (the label shadow's darken source over), read off the
; phone's QuartzCore at run time. Hand-written, ours, MIT: only the varyings' names and the SHAPE of the metadata are
; Apple's convention.

source_filename = "ca_quad_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <2 x float>, <4 x half> }> @ca_quad_vs(i32 %vid) local_unnamed_addr {
  ; corners: 0 (-1,-1) 1 (1,-1) 2 (-1,1) 3 (1,-1) 4 (1,1) 5 (-1,1)
  %c5 = icmp eq i32 %vid, 5
  %c4 = icmp eq i32 %vid, 4
  %c3 = icmp eq i32 %vid, 3
  %c2 = icmp eq i32 %vid, 2
  %c1 = icmp eq i32 %vid, 1
  %r1 = or i1 %c1, %c3
  %right = or i1 %r1, %c4
  %u2 = or i1 %c2, %c4
  %up = or i1 %u2, %c5
  %x = select i1 %right, float 1.000000e+00, float -1.000000e+00
  %y = select i1 %up, float 1.000000e+00, float -1.000000e+00
  %u = select i1 %right, float 1.000000e+00, float 0.000000e+00
  %v = select i1 %up, float 0.000000e+00, float 1.000000e+00
  %p0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %p1 = insertelement <4 x float> %p0, float %y, i32 1
  %t0 = insertelement <2 x float> undef, float %u, i32 0
  %t1 = insertelement <2 x float> %t0, float %v, i32 1
  %o0 = insertvalue <{ <4 x float>, <2 x float>, <4 x half> }> undef, <4 x float> %p1, 0
  %o1 = insertvalue <{ <4 x float>, <2 x float>, <4 x half> }> %o0, <2 x float> %t1, 1
  %o2 = insertvalue <{ <4 x float>, <2 x float>, <4 x half> }> %o1, <4 x half> <half 0xH0000, half 0xH0000, half 0xH0000, half 0xH3800>, 2
  ret <{ <4 x float>, <2 x float>, <4 x half> }> %o2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @ca_quad_vs, !3, !7}
!3 = !{!4, !5, !6}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.vertex_output", !"generated(10texcoord0ADv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"texcoord0A"}
!6 = !{!"air.vertex_output", !"generated(5colorDv4_Dh)", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!7 = !{!8}
!8 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
