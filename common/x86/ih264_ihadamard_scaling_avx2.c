/******************************************************************************
+ *
+ * Copyright (C) 2015 The Android Open Source Project
+ *
+ * Licensed under the Apache License, Version 2.0 (the "License");
+ * you may not use this file except in compliance with the License.
+ * You may obtain a copy of the License at:
+ *
+ * http://www.apache.org/licenses/LICENSE-2.0
+ *
+ * Unless required by applicable law or agreed to in writing, software
+ * distributed under the License is distributed on an "AS IS" BASIS,
+ * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
+ * See the License for the specific language governing permissions and
+ * limitations under the License.
+ *
+ *****************************************************************************
+ * Originally developed and contributed by Ittiam Systems Pvt. Ltd, Bangalore
+*/
/**
+ *******************************************************************************
+ * @file
+ *  ih264_ihadamard_scaling_avx2.c
+ *
+ * @brief
+ *  Contains definition of functions for h264 inverse hadamard 4x4 transform and scaling
+ *
+ * @author
+ *  Priyanka
+ *
+ *  @par List of Functions:
+ *  - ih264_ihadamard_scaling_4x4_avx2()
+ *
+ * @remarks
+ *
+ *******************************************************************************
+ */
/*****************************************************************************/
/* File Includes                                                             */
/*****************************************************************************/

/* User include files */
#include "ih264_typedefs.h"
#include "ih264_defs.h"
#include "ih264_trans_macros.h"
#include "ih264_macros.h"
#include "ih264_trans_data.h"
#include "ih264_size_defs.h"
#include "ih264_structs.h"
#include "ih264_trans_quant_itrans_iquant.h"
#include <immintrin.h>

/*
+ ********************************************************************************
+ *
+ * @brief This function performs a 4x4 inverse hadamard transform on the 4x4 DC coefficients
+ * of a 16x16 intra prediction macroblock, and then performs scaling.
+ * prediction buffer
+ *
+ * @par Description:
+ *  The DC coefficients pass through a 2-stage inverse hadamard transform.
+ *  This inverse transformed content is scaled to based on Qp value.
+ *
+ * @param[in] pi2_src
+ *  input 4x4 block of DC coefficients
+ *
+ * @param[out] pi2_out
+ *  output 4x4 block
+ *
+ * @param[in] pu2_iscal_mat
+ *  pointer to scaling list
+ *
+ * @param[in] pu2_weigh_mat
+ *  pointer to weight matrix
+ *
+ * @param[in] u4_qp_div_6
+ *  Floor (qp/6)
+ *
+ * @param[in] pi4_tmp
+ * temporary buffer of size 1*16
+ *
+ * @returns none
+ *
+ * @remarks none
+ *
+ *******************************************************************************
*/

#include <stdint.h>
#include <string.h>

#include <stdio.h>

#ifdef __ANDROID__
#include "log/log.h"
#include <cutils/log.h>
#endif


void ih264_ihadamard_scaling_4x4_avx2(WORD16* pi2_src,
                                      WORD16* pi2_out,
                                      const UWORD16 *pu2_iscal_mat,
                                      const UWORD16 *pu2_weigh_mat,
                                      UWORD32 u4_qp_div_6,
                                      WORD32* pi4_tmp)
{
    __m128i src_01, src_23;
    __m256i r0_r1, r2_r3, r3_r2;
    __m256i x, y, h, d, u0, u1;
    __m256i t0_t1, t3_t2, x0_x3, x1_x2;
    __m256i src_r0_r1, src_r2_r3, out_16;
    __m256i add_rshift = _mm256_set1_epi32((u4_qp_div_6 < 6) ? (1 << (5 - u4_qp_div_6)) : 0);
    __m256i mult_val = _mm256_set1_epi32((WORD32)pu2_iscal_mat[0] * (WORD32)pu2_weigh_mat[0]);

    UNUSED(pi4_tmp);

    /* Load 4x4 WORD16 block and sign-extend to two 8x32-bit vectors:
     * r0_r1 = [row0 | row1], r2_r3 = [row2 | row3].
     */
    src_01 = _mm_loadu_si128((const __m128i *)(pi2_src));
    src_23 = _mm_loadu_si128((const __m128i *)(pi2_src + 8));
    r0_r1 = _mm256_cvtepi16_epi32(src_01);
    r2_r3 = _mm256_cvtepi16_epi32(src_23);

    /* Horizontal 4-point Hadamard transform in 32-bit:
     * y0 = a0 + a1 + a2 + a3, y1 = a0 + a1 - a2 - a3,
     * y2 = a0 - a1 - a2 + a3, y3 = a0 - a1 + a2 - a3.
     */
    x = _mm256_hadd_epi32(r0_r1, r2_r3);
    y = _mm256_hsub_epi32(r0_r1, r2_r3);
    h = _mm256_hadd_epi32(x, y); /* [y0(r0), y0(r2), y3(r0), y3(r2) | ...] */
    d = _mm256_hsub_epi32(x, y); /* [y1(r0), y1(r2), y2(r0), y2(r2) | ...] */

    u0 = _mm256_unpacklo_epi32(h, d); /* [y0(r0), y1(r0), y0(r2), y1(r2) | ...] */
    u1 = _mm256_unpackhi_epi32(d, h); /* [y2(r0), y3(r0), y2(r2), y3(r2) | ...] */
    r0_r1 = _mm256_unpacklo_epi64(u0, u1); /* [H(row0) | H(row1)] */
    r2_r3 = _mm256_unpackhi_epi64(u0, u1); /* [H(row2) | H(row3)] */

    /* Vertical 4-point Hadamard transform in 32-bit */
    r3_r2 = _mm256_permute2x128_si256(r2_r3, r2_r3, 0x01);
    t0_t1 = _mm256_add_epi32(r0_r1, r3_r2); /* [r0+r3 | r1+r2] */
    t3_t2 = _mm256_sub_epi32(r0_r1, r3_r2); /* [r0-r3 | r1-r2] */
    x0_x3 = _mm256_permute2x128_si256(t0_t1, t3_t2, 0x20); /* [r0+r3 | r0-r3] */
    x1_x2 = _mm256_permute2x128_si256(t0_t1, t3_t2, 0x31); /* [r1+r2 | r1-r2] */
    r0_r1 = _mm256_add_epi32(x0_x3, x1_x2); /* [Z0 | Z1] */
    r2_r3 = _mm256_sub_epi32(x0_x3, x1_x2); /* [Z2 | Z3] */

    /* Scaling */
    src_r0_r1 = _mm256_mullo_epi32(r0_r1, mult_val);
    src_r2_r3 = _mm256_mullo_epi32(r2_r3, mult_val);

    if(u4_qp_div_6 >= 6)
    {
        src_r0_r1 = _mm256_slli_epi32(src_r0_r1, u4_qp_div_6 - 6);
        src_r2_r3 = _mm256_slli_epi32(src_r2_r3, u4_qp_div_6 - 6);
    }
    else
    {
        src_r0_r1 = _mm256_srai_epi32(_mm256_add_epi32(src_r0_r1, add_rshift), 6 - u4_qp_div_6);
        src_r2_r3 = _mm256_srai_epi32(_mm256_add_epi32(src_r2_r3, add_rshift), 6 - u4_qp_div_6);
    }

    /* Pack [Z0, Z2 | Z1, Z3] and permute 64-bit lanes to [Z0, Z1 | Z2, Z3] */
    out_16 = _mm256_packs_epi32(src_r0_r1, src_r2_r3);
    out_16 = _mm256_permute4x64_epi64(out_16, 0xD8);
    _mm256_storeu_si256((__m256i *)(&pi2_out[0]), out_16);
}

