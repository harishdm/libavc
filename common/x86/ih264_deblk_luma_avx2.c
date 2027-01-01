/******************************************************************************
 *
 * Copyright (C) 2015 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at:
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 *****************************************************************************
 * Originally developed and contributed by Ittiam Systems Pvt. Ltd, Bangalore
*/
/*****************************************************************************/
/*                                                                           */
/*  File Name         : ih264_deblk_luma_avx2.c                              */
/*                                                                           */
/*  Description       : Contains function definitions for deblocking         */
/*                                                                           */
/*  List of Functions : ih264_deblk_luma_horz_bslt4_avx2()                   */
/*                      ih264_deblk_luma_vert_bslt4_avx2()                   */
/*                                                                           */
/*  Issues / Problems : None                                                 */
/*                                                                           */
/*  Revision History  :                                                      */
/*                                                                           */
/*         DD MM YYYY   Author(s)       Changes (Describe the changes made)  */
/*         12 02 2015   Naveen Kumar P  Added luma deblocking ssse3          */
/*                                      intrinsics                           */
/*         15 09 2020   Priyanka Bose   AVX2 Intel Intrinsics Support        */
/*****************************************************************************/

/*****************************************************************************/
/* File Includes                                                             */
/*****************************************************************************/

/* System include files */
#include <stdio.h>
#ifdef __ANDROID__
#include "log/log.h"
#include <cutils/log.h>
#endif

/* User include files */
#include "ih264_typedefs.h"
#include "ih264_platform_macros.h"
#include "ih264_deblk_edge_filters.h"
#include "ih264_macros.h"


/*****************************************************************************/
/*                                                                           */
/*  Function Name : ih264_deblk_luma_horz_bslt4_avx2()                       */
/*                                                                           */
/*  Description   : This function performs filtering of a luma block         */
/*                  horizontal edge when boundary strength is less than 4.   */
/*                                                                           */
/*  Inputs        : pu1_src       - pointer to the src sample q0             */
/*                  src_strd      - source stride                            */
/*                  alpha         - alpha value for the boundary             */
/*                  beta          - beta value for the boundary              */
/*                  u4_bs         - packed Boundary strength array           */
/*                  pu1_cliptab   - tc0_table                                */
/*                                                                           */
/*  Globals       : None                                                     */
/*                                                                           */
/*  Processing    : This operation is described in Sec. 8.7.2.3 under the    */
/*                  title "Filtering process for edges for bS less than 4"   */
/*                  in ITU T Rec H.264.                                      */
/*                                                                           */
/*  Outputs       : None                                                     */
/*                                                                           */
/*  Returns       : None                                                     */
/*                                                                           */
/*  Issues        : None                                                     */
/*                                                                           */
/*  Revision History:                                                        */
/*                                                                           */
/*         DD MM YYYY   Author(s)       Changes (Describe the changes made)  */
/*         12 02 2015   Naveen Kumar P  Initial version                      */
/*         15 09 2020   Priyanka Bose   AVX2 Intel Intrinsics Support        */
/*****************************************************************************/
void ih264_deblk_luma_horz_bslt4_avx2(UWORD8 *pu1_src,
                                       WORD32 src_strd,
                                       WORD32 alpha,
                                       WORD32 beta,
                                       UWORD32 u4_bs,
                                       const UWORD8 *pu1_cliptab)
{
    WORD32 pos_p2, pos_p1, pos_p0, pos_q1, pos_q2;
    UWORD8 *pu1_horz_pixel;
    UWORD8 u1_bs0, u1_bs1, u1_bs2, u1_bs3;
    UWORD8 clip0, clip1, clip2, clip3;
    __m256i zero = _mm256_setzero_si256();
    __m256i alpha_16, beta_16, bs_16, bs_mask_16, tc0_16, neg_tc0_16, tc_16, neg_tc_16;
    __m256i p0_16, p1_16, p2_16, q0_16, q1_16, q2_16;
    __m256i cond_p0q0, cond_p1p0, cond_q1q0, filt_mask, ap_mask, aq_mask;
    __m256i delta_16, p0_new_16, q0_new_16, p0q0_new;
    __m256i avg_p0q0, dp1_16, dq1_16, p1_new_16, q1_new_16, p1q1_new;

    pu1_horz_pixel = pu1_src - (src_strd << 2);

    pos_q1 = src_strd;
    pos_q2 = X2(src_strd);
    pos_p0 = X3(src_strd);
    pos_p1 = X2(src_strd);
    pos_p2 = src_strd;

    p0_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(pu1_horz_pixel + pos_p0)));
    p1_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(pu1_horz_pixel + pos_p1)));
    p2_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(pu1_horz_pixel + pos_p2)));
    q0_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(pu1_src)));
    q1_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(pu1_src + pos_q1)));
    q2_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(pu1_src + pos_q2)));

    u1_bs0 = (u4_bs >> 24) & 0xff;
    u1_bs1 = (u4_bs >> 16) & 0xff;
    u1_bs2 = (u4_bs >> 8) & 0xff;
    u1_bs3 = (u4_bs >> 0) & 0xff;
    clip0 = pu1_cliptab[u1_bs0];
    clip1 = pu1_cliptab[u1_bs1];
    clip2 = pu1_cliptab[u1_bs2];
    clip3 = pu1_cliptab[u1_bs3];

    alpha_16 = _mm256_set1_epi16((WORD16)alpha);
    beta_16 = _mm256_set1_epi16((WORD16)beta);

    bs_16 = _mm256_set_epi16(u1_bs3, u1_bs3, u1_bs3, u1_bs3,
                             u1_bs2, u1_bs2, u1_bs2, u1_bs2,
                             u1_bs1, u1_bs1, u1_bs1, u1_bs1,
                             u1_bs0, u1_bs0, u1_bs0, u1_bs0);
    bs_mask_16 = _mm256_cmpgt_epi16(bs_16, zero);

    tc0_16 = _mm256_set_epi16(clip3, clip3, clip3, clip3,
                              clip2, clip2, clip2, clip2,
                              clip1, clip1, clip1, clip1,
                              clip0, clip0, clip0, clip0);

    /* Filter decision: (bs != 0) && (|p0 - q0| < alpha) && (|p1 - p0| < beta) && (|q1 - q0| < beta) */
    cond_p0q0 = _mm256_cmpgt_epi16(alpha_16, _mm256_abs_epi16(_mm256_sub_epi16(p0_16, q0_16)));
    cond_p1p0 = _mm256_cmpgt_epi16(beta_16, _mm256_abs_epi16(_mm256_sub_epi16(p1_16, p0_16)));
    cond_q1q0 = _mm256_cmpgt_epi16(beta_16, _mm256_abs_epi16(_mm256_sub_epi16(q1_16, q0_16)));
    filt_mask = _mm256_and_si256(_mm256_and_si256(bs_mask_16, cond_p0q0),
                                 _mm256_and_si256(cond_p1p0, cond_q1q0));

    /* a_p = (|p2 - p0| < beta), a_q = (|q2 - q0| < beta); masks are -1 when true, 0 when false */
    ap_mask = _mm256_cmpgt_epi16(beta_16, _mm256_abs_epi16(_mm256_sub_epi16(p2_16, p0_16)));
    aq_mask = _mm256_cmpgt_epi16(beta_16, _mm256_abs_epi16(_mm256_sub_epi16(q2_16, q0_16)));

    /* tc = tc0 + (a_p < beta) + (a_q < beta) */
    tc_16 = _mm256_sub_epi16(_mm256_sub_epi16(tc0_16, ap_mask), aq_mask);
    neg_tc_16 = _mm256_sub_epi16(zero, tc_16);

    /* delta = CLIP3(-tc, tc, (((q0 - p0) << 2) + (p1 - q1) + 4) >> 3) */
    delta_16 = _mm256_slli_epi16(_mm256_sub_epi16(q0_16, p0_16), 2);
    delta_16 = _mm256_add_epi16(delta_16, _mm256_sub_epi16(p1_16, q1_16));
    delta_16 = _mm256_srai_epi16(_mm256_add_epi16(delta_16, _mm256_set1_epi16(4)), 3);
    delta_16 = _mm256_min_epi16(tc_16, _mm256_max_epi16(neg_tc_16, delta_16));
    delta_16 = _mm256_and_si256(delta_16, filt_mask);

    /* p0' = CLIP_U8(p0 + delta), q0' = CLIP_U8(q0 - delta) */
    p0_new_16 = _mm256_add_epi16(p0_16, delta_16);
    q0_new_16 = _mm256_sub_epi16(q0_16, delta_16);
    p0q0_new = _mm256_packus_epi16(p0_new_16, q0_new_16);
    p0q0_new = _mm256_permute4x64_epi64(p0q0_new, 0xD8);
    _mm256_storeu2_m128i((__m128i *)(pu1_src),
                         (__m128i *)(pu1_horz_pixel + pos_p0), p0q0_new);

    /* p1' and q1' filtering when filt_mask && ap_mask / aq_mask */
    avg_p0q0 = _mm256_avg_epu16(p0_16, q0_16);
    neg_tc0_16 = _mm256_sub_epi16(zero, tc0_16);

    dp1_16 = _mm256_sub_epi16(_mm256_add_epi16(p2_16, avg_p0q0), _mm256_slli_epi16(p1_16, 1));
    dp1_16 = _mm256_srai_epi16(dp1_16, 1);
    dp1_16 = _mm256_min_epi16(tc0_16, _mm256_max_epi16(neg_tc0_16, dp1_16));
    dp1_16 = _mm256_and_si256(dp1_16, _mm256_and_si256(filt_mask, ap_mask));
    p1_new_16 = _mm256_add_epi16(p1_16, dp1_16);

    dq1_16 = _mm256_sub_epi16(_mm256_add_epi16(q2_16, avg_p0q0), _mm256_slli_epi16(q1_16, 1));
    dq1_16 = _mm256_srai_epi16(dq1_16, 1);
    dq1_16 = _mm256_min_epi16(tc0_16, _mm256_max_epi16(neg_tc0_16, dq1_16));
    dq1_16 = _mm256_and_si256(dq1_16, _mm256_and_si256(filt_mask, aq_mask));
    q1_new_16 = _mm256_add_epi16(q1_16, dq1_16);

    p1q1_new = _mm256_packus_epi16(p1_new_16, q1_new_16);
    p1q1_new = _mm256_permute4x64_epi64(p1q1_new, 0xD8);
    _mm256_storeu2_m128i((__m128i *)(pu1_src + pos_q1),
                         (__m128i *)(pu1_horz_pixel + pos_p1), p1q1_new);
}
