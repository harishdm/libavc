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
/*****************************************************************************/
/* File Includes                                                             */
/*****************************************************************************/

#include <immintrin.h>
#include "ih264_typedefs.h"
#include "ih264_macros.h"
#include "ih264_platform_macros.h"
#include "ih264_weighted_pred.h"
#include <stdint.h>
#include <string.h>

#include <stdio.h>


/*****************************************************************************/
/*                                                                           */
/*  Function Name : ih264_weighted_bi_pred_luma_avx2                         */
/*                                                                           */
/*  Description   : This function performs the weighted biprediction as      */
/*                  described in sec 8.4.2.3.2 titled "Weighted sample       */
/*                  prediction process" for luma. The function gets two      */
/*                  ht x wd blocks, weights them, adds them, rounds off the  */
/*                  sum, offsets it, saturates it to unsigned 8-bit and      */
/*                  stores it in the destination block. (ht,wd) can be       */
/*                  (4,4), (8,4), (4,8), (8,8), (16,8), (8,16) or (16,16).   */
/*                                                                           */
/*  Inputs        : pu1_src1  - Pointer to source 1                          */
/*                  pu1_src2  - Pointer to source 2                          */
/*                  pu1_dst   - Pointer to destination                       */
/*                  src_strd1 - stride for source 1                          */
/*                  src_strd2 - stride for source 2                          */
/*                  dst_strd2 - stride for destination                       */
/*                  log_wd    - number of bits to be rounded off             */
/*                  wt1       - weight value for source 1                    */
/*                  wt2       - weight value for source 2                    */
/*                  ofst1     - offset value for source 1                    */
/*                  ofst2     - offset value for source 2                    */
/*                  ht        - height of the block                          */
/*                  wd        - width of the block                           */
/*                                                                           */
/*  Issues        : None                                                     */
/*                                                                           */
/*  Revision History:                                                        */
/*                                                                           */
/*         DD MM YYYY   Author(s)       Changes                              */
/*         04 02 2015   Kaushik         Initial Version                      */
/*                      Senthoor                                             */
/*         15 09 2020   Priyanka Bose   AVX2 Intel Intrinsics Support        */
/*****************************************************************************/
void ih264_weighted_bi_pred_luma_avx2(UWORD8 *pu1_src1,
                                       UWORD8 *pu1_src2,
                                       UWORD8 *pu1_dst,
                                       WORD32 src_strd1,
                                       WORD32 src_strd2,
                                       WORD32 dst_strd,
                                       WORD32 log_wd,
                                       WORD32 wt1,
                                       WORD32 wt2,
                                       WORD32 ofst1,
                                       WORD32 ofst2,
                                       WORD32 ht,
                                       WORD32 wd)
{
    WORD32 ofst, shft, wt_pair;
    __m256i wt_12, ofst_32;

    wt1 = (WORD16)(wt1 & 0xffff);
    wt2 = (WORD16)(wt2 & 0xffff);
    ofst1 = (WORD8)(ofst1 & 0xff);
    ofst2 = (WORD8)(ofst2 & 0xff);
    ofst = (ofst1 + ofst2 + 1) >> 1;
    shft = log_wd + 1;
    ofst = (1 << log_wd) + (WORD32)((UWORD32)ofst << shft);

    wt_pair = (WORD32)(((UWORD32)(UWORD16)wt1) | (((UWORD32)(UWORD16)wt2) << 16));
    wt_12 = _mm256_set1_epi32(wt_pair);
    ofst_32 = _mm256_set1_epi32(ofst);

    if(wd == 4)
    {
        __m128i s1_0123, s2_0123, r01, r23;
        __m256i s1_16, s2_16, p_lo, p_hi, res_lo, res_hi, res_16, res_8;

        do
        {
            s1_0123 = _mm_unpacklo_epi64(
                _mm_unpacklo_epi32(loadu_32(pu1_src1), loadu_32(pu1_src1 + src_strd1)),
                _mm_unpacklo_epi32(loadu_32(pu1_src1 + (src_strd1 << 1)),
                                   loadu_32(pu1_src1 + src_strd1 * 3)));
            s2_0123 = _mm_unpacklo_epi64(
                _mm_unpacklo_epi32(loadu_32(pu1_src2), loadu_32(pu1_src2 + src_strd2)),
                _mm_unpacklo_epi32(loadu_32(pu1_src2 + (src_strd2 << 1)),
                                   loadu_32(pu1_src2 + src_strd2 * 3)));

            s1_16 = _mm256_cvtepu8_epi16(s1_0123);
            s2_16 = _mm256_cvtepu8_epi16(s2_0123);

            p_lo = _mm256_unpacklo_epi16(s1_16, s2_16); /* lo: row0, hi: row2 */
            p_hi = _mm256_unpackhi_epi16(s1_16, s2_16); /* lo: row1, hi: row3 */

            res_lo = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_lo, wt_12), ofst_32), shft);
            res_hi = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_hi, wt_12), ofst_32), shft);

            res_16 = _mm256_packs_epi32(res_lo, res_hi); /* lo: row0,row1 | hi: row2,row3 */
            res_8 = _mm256_packus_epi16(res_16, res_16);

            r01 = _mm256_castsi256_si128(res_8);
            r23 = _mm256_extracti128_si256(res_8, 1);

            *((WORD32 *)(pu1_dst)) = _mm_cvtsi128_si32(r01);
            *((WORD32 *)(pu1_dst + dst_strd)) = _mm_cvtsi128_si32(_mm_srli_si128(r01, 4));
            *((WORD32 *)(pu1_dst + (dst_strd << 1))) = _mm_cvtsi128_si32(r23);
            *((WORD32 *)(pu1_dst + dst_strd * 3)) = _mm_cvtsi128_si32(_mm_srli_si128(r23, 4));

            ht -= 4;
            pu1_src1 += src_strd1 << 2;
            pu1_src2 += src_strd2 << 2;
            pu1_dst += dst_strd << 2;
        }
        while(ht > 0);
    }
    else if(wd == 8)
    {
        __m128i s1_01, s2_01;
        __m256i s1_16, s2_16, p_lo, p_hi, res_lo, res_hi, res_16, res_8;

        do
        {
            s1_01 = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)pu1_src1),
                                       _mm_loadl_epi64((const __m128i *)(pu1_src1 + src_strd1)));
            s2_01 = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)pu1_src2),
                                       _mm_loadl_epi64((const __m128i *)(pu1_src2 + src_strd2)));

            s1_16 = _mm256_cvtepu8_epi16(s1_01); /* lo: row0[0..7], hi: row1[0..7] */
            s2_16 = _mm256_cvtepu8_epi16(s2_01);

            p_lo = _mm256_unpacklo_epi16(s1_16, s2_16); /* lo: row0[0..3], hi: row1[0..3] */
            p_hi = _mm256_unpackhi_epi16(s1_16, s2_16); /* lo: row0[4..7], hi: row1[4..7] */

            res_lo = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_lo, wt_12), ofst_32), shft);
            res_hi = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_hi, wt_12), ofst_32), shft);

            res_16 = _mm256_packs_epi32(res_lo, res_hi); /* lo: row0[0..7] | hi: row1[0..7] */
            res_8 = _mm256_packus_epi16(res_16, res_16);

            _mm_storel_epi64((__m128i *)pu1_dst, _mm256_castsi256_si128(res_8));
            _mm_storel_epi64((__m128i *)(pu1_dst + dst_strd), _mm256_extracti128_si256(res_8, 1));

            ht -= 2;
            pu1_src1 += src_strd1 << 1;
            pu1_src2 += src_strd2 << 1;
            pu1_dst += dst_strd << 1;
        }
        while(ht > 0);
    }
    else /* wd == 16 */
    {
        __m256i s1_16, s2_16, p_lo, p_hi, res_lo, res_hi, res_16, res_8;
        __m128i res_128;

        do
        {
            s1_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)pu1_src1));
            s2_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)pu1_src2));

            p_lo = _mm256_unpacklo_epi16(s1_16, s2_16); /* lo: [0..3], hi: [8..11] */
            p_hi = _mm256_unpackhi_epi16(s1_16, s2_16); /* lo: [4..7], hi: [12..15] */

            res_lo = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_lo, wt_12), ofst_32), shft);
            res_hi = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_hi, wt_12), ofst_32), shft);

            res_16 = _mm256_packs_epi32(res_lo, res_hi); /* lo: [0..7] | hi: [8..15] */
            res_8 = _mm256_packus_epi16(res_16, res_16);

            res_128 = _mm_unpacklo_epi64(_mm256_castsi256_si128(res_8),
                                         _mm256_extracti128_si256(res_8, 1));
            _mm_storeu_si128((__m128i *)pu1_dst, res_128);

            ht--;
            pu1_src1 += src_strd1;
            pu1_src2 += src_strd2;
            pu1_dst += dst_strd;
        }
        while(ht > 0);
    }
}


/*****************************************************************************/
/*                                                                           */
/*  Function Name : ih264_weighted_bi_pred_chroma_avx2                       */
/*                                                                           */
/*  Description   : This function performs the weighted biprediction as      */
/*                  described in sec 8.4.2.3.2 titled "Weighted sample       */
/*                  prediction process" for chroma. The function gets two    */
/*                  ht x wd blocks, weights them, adds them, rounds off the  */
/*                  sum, offsets it, saturates it to unsigned 8-bit and      */
/*                  stores it in the destination block. (ht,wd) can be       */
/*                  (2,2), (4,2), (2,4), (4,4), (8,4), (4,8) or (8,8).       */
/*                                                                           */
/*  Inputs        : pu1_src1  - Pointer to source 1                          */
/*                  pu1_src2  - Pointer to source 2                          */
/*                  pu1_dst   - Pointer to destination                       */
/*                  src_strd1 - stride for source 1                          */
/*                  src_strd2 - stride for source 2                          */
/*                  dst_strd2 - stride for destination                       */
/*                  log_wd    - number of bits to be rounded off             */
/*                  wt1       - weight values for u and v in source 1        */
/*                  wt2       - weight values for u and v in source 2        */
/*                  ofst1     - offset value for u and v in source 1         */
/*                  ofst2     - offset value for u and v in source 2         */
/*                  ht        - height of the block                          */
/*                  wd        - width of the block                           */
/*                                                                           */
/*  Issues        : None                                                     */
/*                                                                           */
/*  Revision History:                                                        */
/*                                                                           */
/*         DD MM YYYY   Author(s)       Changes                              */
/*         04 02 2015   Kaushik         Initial Version                      */
/*                      Senthoor                                             */
/*         15 09 2020   Priyanka Bose   AVX2 Intel Intrinsics Support        */
/*****************************************************************************/
void ih264_weighted_bi_pred_chroma_avx2(UWORD8 *pu1_src1,
                                         UWORD8 *pu1_src2,
                                         UWORD8 *pu1_dst,
                                         WORD32 src_strd1,
                                         WORD32 src_strd2,
                                         WORD32 dst_strd,
                                         WORD32 log_wd,
                                         WORD32 wt1,
                                         WORD32 wt2,
                                         WORD32 ofst1,
                                         WORD32 ofst2,
                                         WORD32 ht,
                                         WORD32 wd)
{
    WORD32 wt1_u, wt1_v, wt2_u, wt2_v;
    WORD32 ofst1_u, ofst2_u, ofst_u;
    WORD32 ofst1_v, ofst2_v, ofst_v;
    WORD32 shft, wt_u_pair, wt_v_pair;

    shft = log_wd + 1;

    wt1_u = (WORD16)(wt1 & 0xffff);
    wt1_v = (WORD16)(wt1 >> 16);
    wt2_u = (WORD16)(wt2 & 0xffff);
    wt2_v = (WORD16)(wt2 >> 16);

    ofst1_u = (WORD8)(ofst1 & 0xff);
    ofst1_v = (WORD8)(ofst1 >> 8);
    ofst2_u = (WORD8)(ofst2 & 0xff);
    ofst2_v = (WORD8)(ofst2 >> 8);

    ofst_u = (ofst1_u + ofst2_u + 1) >> 1;
    ofst_v = (ofst1_v + ofst2_v + 1) >> 1;
    ofst_u = (1 << log_wd) + (WORD32)((UWORD32)ofst_u << shft);
    ofst_v = (1 << log_wd) + (WORD32)((UWORD32)ofst_v << shft);

    wt_u_pair = (WORD32)(((UWORD32)(UWORD16)wt1_u) | (((UWORD32)(UWORD16)wt2_u) << 16));
    wt_v_pair = (WORD32)(((UWORD32)(UWORD16)wt1_v) | (((UWORD32)(UWORD16)wt2_v) << 16));

    if(wd == 2)
    {
        __m128i wt_uv_12 = _mm_set_epi32(wt_v_pair, wt_u_pair, wt_v_pair, wt_u_pair);
        __m128i ofst_uv_32 = _mm_set_epi32(ofst_v, ofst_u, ofst_v, ofst_u);
        __m128i zero_128 = _mm_setzero_si128();
        __m128i s1_01, s2_01, s1_16, s2_16, p_lo, p_hi, res_lo, res_hi, res_8;

        do
        {
            s1_01 = _mm_unpacklo_epi32(loadu_32(pu1_src1), loadu_32(pu1_src1 + src_strd1));
            s2_01 = _mm_unpacklo_epi32(loadu_32(pu1_src2), loadu_32(pu1_src2 + src_strd2));

            s1_16 = _mm_cvtepu8_epi16(s1_01);
            s2_16 = _mm_cvtepu8_epi16(s2_01);

            p_lo = _mm_unpacklo_epi16(s1_16, s2_16); /* row0: U0, V0, U1, V1 */
            p_hi = _mm_unpackhi_epi16(s1_16, s2_16); /* row1: U0, V0, U1, V1 */

            res_lo = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(p_lo, wt_uv_12), ofst_uv_32), shft);
            res_hi = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(p_hi, wt_uv_12), ofst_uv_32), shft);

            res_8 = _mm_packus_epi16(_mm_packs_epi32(res_lo, res_hi), zero_128);

            *((WORD32 *)(pu1_dst)) = _mm_cvtsi128_si32(res_8);
            *((WORD32 *)(pu1_dst + dst_strd)) = _mm_cvtsi128_si32(_mm_srli_si128(res_8, 4));

            ht -= 2;
            pu1_src1 += src_strd1 << 1;
            pu1_src2 += src_strd2 << 1;
            pu1_dst += dst_strd << 1;
        }
        while(ht > 0);
    }
    else if(wd == 4)
    {
        __m256i wt_uv_12 = _mm256_set_epi32(wt_v_pair, wt_u_pair, wt_v_pair, wt_u_pair,
                                            wt_v_pair, wt_u_pair, wt_v_pair, wt_u_pair);
        __m256i ofst_uv_32 = _mm256_set_epi32(ofst_v, ofst_u, ofst_v, ofst_u,
                                              ofst_v, ofst_u, ofst_v, ofst_u);
        __m128i s1_01, s2_01;
        __m256i s1_16, s2_16, p_lo, p_hi, res_lo, res_hi, res_16, res_8;

        do
        {
            s1_01 = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)pu1_src1),
                                       _mm_loadl_epi64((const __m128i *)(pu1_src1 + src_strd1)));
            s2_01 = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)pu1_src2),
                                       _mm_loadl_epi64((const __m128i *)(pu1_src2 + src_strd2)));

            s1_16 = _mm256_cvtepu8_epi16(s1_01);
            s2_16 = _mm256_cvtepu8_epi16(s2_01);

            p_lo = _mm256_unpacklo_epi16(s1_16, s2_16);
            p_hi = _mm256_unpackhi_epi16(s1_16, s2_16);

            res_lo = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_lo, wt_uv_12), ofst_uv_32), shft);
            res_hi = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_hi, wt_uv_12), ofst_uv_32), shft);

            res_16 = _mm256_packs_epi32(res_lo, res_hi);
            res_8 = _mm256_packus_epi16(res_16, res_16);

            _mm_storel_epi64((__m128i *)pu1_dst, _mm256_castsi256_si128(res_8));
            _mm_storel_epi64((__m128i *)(pu1_dst + dst_strd), _mm256_extracti128_si256(res_8, 1));

            ht -= 2;
            pu1_src1 += src_strd1 << 1;
            pu1_src2 += src_strd2 << 1;
            pu1_dst += dst_strd << 1;
        }
        while(ht > 0);
    }
    else /* wd == 8 */
    {
        __m256i wt_uv_12 = _mm256_set_epi32(wt_v_pair, wt_u_pair, wt_v_pair, wt_u_pair,
                                            wt_v_pair, wt_u_pair, wt_v_pair, wt_u_pair);
        __m256i ofst_uv_32 = _mm256_set_epi32(ofst_v, ofst_u, ofst_v, ofst_u,
                                              ofst_v, ofst_u, ofst_v, ofst_u);
        __m256i s1_16, s2_16, p_lo, p_hi, res_lo, res_hi, res_16, res_8;
        __m128i res_128;

        do
        {
            s1_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)pu1_src1));
            s2_16 = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)pu1_src2));

            p_lo = _mm256_unpacklo_epi16(s1_16, s2_16);
            p_hi = _mm256_unpackhi_epi16(s1_16, s2_16);

            res_lo = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_lo, wt_uv_12), ofst_uv_32), shft);
            res_hi = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(p_hi, wt_uv_12), ofst_uv_32), shft);

            res_16 = _mm256_packs_epi32(res_lo, res_hi);
            res_8 = _mm256_packus_epi16(res_16, res_16);

            res_128 = _mm_unpacklo_epi64(_mm256_castsi256_si128(res_8),
                                         _mm256_extracti128_si256(res_8, 1));
            _mm_storeu_si128((__m128i *)pu1_dst, res_128);

            ht--;
            pu1_src1 += src_strd1;
            pu1_src2 += src_strd2;
            pu1_dst += dst_strd;
        }
        while(ht > 0);
    }
}
