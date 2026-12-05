; tri_fbv_fs, tri_fbh_fs with a varying beside the fetch: the LLVM IR a Metal compiler would emit for
;
;     fragment half4 tri_fbv_fs(half4 color [[stage_in]], half4 c [[color(0)]])
;     {
;       return half4(c.g, c.b, c.r, color.a);   // [[color(0)]]
;     }
;
; Paired with tri_hcolor_vs (whose colours have alpha 1). A varying takes r0.x for its barycentrics and moves the
; fragment's coordinate, which the fetch reads, to another register -- CoreAnimation's TcimBdsoA2Xhf_Ialp has both,
; and its fetch read zeros on veux. Over a Clear to 40 80 bf ff: 80 bf 40 ff in every pixel, as tri_fbh_fs.
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_fbv_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x half> @tri_fbv_fs(<4 x half> %color, <4 x half> %c) local_unnamed_addr {
  %v = shufflevector <4 x half> %c, <4 x half> %color, <4 x i32> <i32 1, i32 2, i32 0, i32 7>
  ret <4 x half> %v
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_fbv_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_Dh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!7 = !{i32 1, !"air.render_target", i32 0, !"air.arg_type_name", !"half4", !"air.arg_name", !"c"}
