/*
 * Clean-room MIT block-level transcoders:
 *   BC1 RGB/RGBA (UNORM/sRGB) -> ETC2 R8G8B8 / ETC2 R8G8B8A1
 *   BC4 UNORM/SNORM           -> EAC R11 UNORM/SNORM
 *   BC5 UNORM/SNORM           -> EAC R11G11 UNORM/SNORM
 *
 * Copyright 2026 Amphora Contributors
 * SPDX-License-Identifier: MIT
 */

#include "wrapper_bcn_etc2.h"

#include <limits.h>
#include <string.h>

/* Khronos Data Format Specification EAC modifier tables (16 x 8). */
static const int8_t eac_mod_table[16][8] = {
   {  -3,  -6,  -9, -15,  2,  5,  8, 14 },
   {  -3,  -7, -10, -13,  2,  6,  9, 12 },
   {  -2,  -5,  -8, -13,  1,  4,  7, 12 },
   {  -2,  -4,  -6, -13,  1,  3,  5, 12 },
   {  -3,  -6,  -8, -12,  2,  5,  7, 11 },
   {  -3,  -7,  -9, -11,  2,  6,  8, 10 },
   {  -4,  -7,  -8, -11,  3,  6,  7, 10 },
   {  -3,  -5,  -8, -11,  2,  4,  7, 10 },
   {  -2,  -6,  -8, -10,  1,  5,  7,  9 },
   {  -2,  -5,  -8, -10,  1,  4,  7,  9 },
   {  -2,  -4,  -8, -10,  1,  3,  7,  9 },
   {  -2,  -5,  -7, -10,  1,  4,  6,  9 },
   {  -3,  -4,  -7, -10,  2,  3,  6,  9 },
   {  -1,  -2,  -3, -10,  0,  1,  2,  9 },
   {  -4,  -6,  -8,  -9,  3,  5,  7,  8 },
   {  -3,  -5,  -7,  -9,  2,  4,  6,  8 },
};

static const int8_t eac_mod_min[16] = {
   -15, -13, -13, -13, -12, -11, -11, -11,
   -10, -10, -10, -10, -10, -10,  -9,  -9,
};

static const int8_t eac_mod_max[16] = {
   14, 12, 12, 12, 11, 10, 10, 10,
    9,  9,  9,  9,  9,  9,  8,  8,
};

/* Khronos ETC1/ETC2 opaque & punchthrough intensity modifier tables. */
static const int16_t etc_mod_opaque[8][4] = {
   {  2,   8,  -2,   -8 },
   {  5,  17,  -5,  -17 },
   {  9,  29,  -9,  -29 },
   { 13,  42, -13,  -42 },
   { 18,  60, -18,  -60 },
   { 24,  80, -24,  -80 },
   { 33, 106, -33, -106 },
   { 47, 183, -47, -183 },
};

static const int16_t etc_mod_punch[8][4] = {
   { 0,   8, 0,   -8 },
   { 0,  17, 0,  -17 },
   { 0,  29, 0,  -29 },
   { 0,  42, 0,  -42 },
   { 0,  60, 0,  -60 },
   { 0,  80, 0,  -80 },
   { 0, 106, 0, -106 },
   { 0, 183, 0, -183 },
};

static const int16_t etc2_dist[8] = { 3, 6, 11, 16, 23, 32, 41, 64 };

static inline int
clamp_i(int v, int lo, int hi)
{
   return v < lo ? lo : (v > hi ? hi : v);
}

static inline int
div_round_nearest(int num, int den)
{
   if (num >= 0)
      return (num + den / 2) / den;
   return -((-num + den / 2) / den);
}

/* =========================================================================
 * BC4 UNORM/SNORM -> EAC R11 UNORM/SNORM
 * ========================================================================= */

static uint64_t
eac_eval_candidate(const int pal[8], const uint8_t cnt[8],
                   int base, int mult, int tbl, bool is_signed,
                   uint8_t best_idx_out[8])
{
   const int lo = is_signed ? -1023 : 0;
   const int hi = is_signed ? 1023 : 2047;
   const int base11 = is_signed ? (base * 8) : (base * 8 + 4);
   const int step = mult ? (mult * 8) : 1;

   int eac_vals[8];
   for (int j = 0; j < 8; j++)
      eac_vals[j] = clamp_i(base11 + (int)eac_mod_table[tbl][j] * step, lo, hi);

   uint64_t err = 0;
   for (int k = 0; k < 8; k++) {
      if (!cnt[k]) {
         best_idx_out[k] = 0;
         continue;
      }
      int target = pal[k];
      int best_d = INT_MAX;
      uint8_t best_j = 0;
      for (int j = 0; j < 8; j++) {
         int d = eac_vals[j] - target;
         int d2 = d * d;
         if (d2 < best_d) {
            best_d = d2;
            best_j = (uint8_t)j;
         }
      }
      best_idx_out[k] = best_j;
      err += (uint64_t)best_d * (uint64_t)cnt[k];
   }
   return err;
}

static void
eac_pack_block(uint8_t out[8], int base, int mult, int tbl, bool is_signed,
               const uint8_t pix_bc_idx[16], const uint8_t pal_to_eac[8])
{
   out[0] = is_signed ? (uint8_t)(int8_t)clamp_i(base, -127, 127)
                      : (uint8_t)clamp_i(base, 0, 255);
   out[1] = (uint8_t)(((mult & 0xf) << 4) | (tbl & 0xf));

   /* EAC stores 16 x 3-bit indices MSB-first in column-major order:
    * pixel (x, y) is at shift 45 - 3 * (x * 4 + y), while BC4 is row-major y * 4 + x. */
   uint64_t bits = 0;
   for (int x = 0; x < 4; x++) {
      for (int y = 0; y < 4; y++) {
         uint32_t eidx = pal_to_eac[pix_bc_idx[y * 4 + x]];
         int shift = 45 - 3 * (x * 4 + y);
         bits |= (uint64_t)(eidx & 7u) << shift;
      }
   }
   out[2] = (uint8_t)(bits >> 40);
   out[3] = (uint8_t)(bits >> 32);
   out[4] = (uint8_t)(bits >> 24);
   out[5] = (uint8_t)(bits >> 16);
   out[6] = (uint8_t)(bits >> 8);
   out[7] = (uint8_t)(bits);
}

void
wrapper_bcn_transcode_bc4_to_eac_block(const uint8_t bc[8], uint8_t out[8],
                                       bool is_signed)
{
   int pal[8];
   bool six_val = false;
   if (!is_signed) {
      int e0 = (int)bc[0];
      int e1 = (int)bc[1];
      int p0 = (e0 << 3) | (e0 >> 5);
      int p1 = (e1 << 3) | (e1 >> 5);
      pal[0] = p0;
      pal[1] = p1;
      if (e0 > e1) {
         pal[2] = (6 * p0 + 1 * p1 + 3) / 7;
         pal[3] = (5 * p0 + 2 * p1 + 3) / 7;
         pal[4] = (4 * p0 + 3 * p1 + 3) / 7;
         pal[5] = (3 * p0 + 4 * p1 + 3) / 7;
         pal[6] = (2 * p0 + 5 * p1 + 3) / 7;
         pal[7] = (1 * p0 + 6 * p1 + 3) / 7;
      } else {
         six_val = true;
         pal[2] = (4 * p0 + 1 * p1 + 2) / 5;
         pal[3] = (3 * p0 + 2 * p1 + 2) / 5;
         pal[4] = (2 * p0 + 3 * p1 + 2) / 5;
         pal[5] = (1 * p0 + 4 * p1 + 2) / 5;
         pal[6] = 0;
         pal[7] = 2047;
      }
   } else {
      int e0 = (int)(int8_t)bc[0];
      int e1 = (int)(int8_t)bc[1];
      if (e0 < -127) e0 = -127;
      if (e1 < -127) e1 = -127;
      int p0 = div_round_nearest(e0 * 1023, 127);
      int p1 = div_round_nearest(e1 * 1023, 127);
      pal[0] = p0;
      pal[1] = p1;
      if (e0 > e1) {
         pal[2] = div_round_nearest(6 * p0 + 1 * p1, 7);
         pal[3] = div_round_nearest(5 * p0 + 2 * p1, 7);
         pal[4] = div_round_nearest(4 * p0 + 3 * p1, 7);
         pal[5] = div_round_nearest(3 * p0 + 4 * p1, 7);
         pal[6] = div_round_nearest(2 * p0 + 5 * p1, 7);
         pal[7] = div_round_nearest(1 * p0 + 6 * p1, 7);
      } else {
         six_val = true;
         pal[2] = div_round_nearest(4 * p0 + 1 * p1, 5);
         pal[3] = div_round_nearest(3 * p0 + 2 * p1, 5);
         pal[4] = div_round_nearest(2 * p0 + 3 * p1, 5);
         pal[5] = div_round_nearest(1 * p0 + 4 * p1, 5);
         pal[6] = -1023;
         pal[7] = 1023;
      }
   }

   uint64_t idx_bits = (uint64_t)bc[2] | ((uint64_t)bc[3] << 8) |
                       ((uint64_t)bc[4] << 16) | ((uint64_t)bc[5] << 24) |
                       ((uint64_t)bc[6] << 32) | ((uint64_t)bc[7] << 40);

   uint8_t pix_idx[16];
   uint8_t cnt[8] = { 0 };
   int min_v = INT_MAX, max_v = INT_MIN;
   for (int i = 0; i < 16; i++) {
      uint8_t k = (uint8_t)((idx_bits >> (3 * i)) & 7u);
      pix_idx[i] = k;
      cnt[k]++;
      if (pal[k] < min_v) min_v = pal[k];
      if (pal[k] > max_v) max_v = pal[k];
   }

   const int b_lo = is_signed ? -127 : 0;
   const int b_hi = is_signed ? 127 : 255;

   /* Exact zero-error encoding for constant blocks using mult = 0. */
   if (min_v == max_v) {
      int base = is_signed ? clamp_i(div_round_nearest(min_v, 8), b_lo, b_hi)
                           : clamp_i((min_v - 4 + 4) / 8, b_lo, b_hi);
      int delta = min_v - (is_signed ? base * 8 : base * 8 + 4);
      int tbl = 13;
      uint8_t eidx = 4; /* mod 0 */
      if (delta == -4) { tbl = 14; eidx = 0; }
      else if (delta == 3) { tbl = 14; eidx = 4; }
      else if (delta == -3) { tbl = 13; eidx = 2; }
      else if (delta == -2) { tbl = 13; eidx = 1; }
      else if (delta == -1) { tbl = 13; eidx = 0; }
      else if (delta == 1) { tbl = 13; eidx = 5; }
      else if (delta == 2) { tbl = 13; eidx = 6; }
      else if (delta != 0) {
         uint8_t tmp[8];
         uint64_t best = UINT64_MAX;
         for (int t = 0; t < 16; t++) {
            uint64_t e = eac_eval_candidate(pal, cnt, base, 0, t, is_signed, tmp);
            if (e < best) {
               best = e;
               tbl = t;
               eidx = tmp[pix_idx[0]];
               if (e == 0) break;
            }
         }
      }
      uint8_t map[8];
      memset(map, eidx, sizeof(map));
      eac_pack_block(out, base, 0, tbl, is_signed, pix_idx, map);
      return;
   }

   uint64_t best_err = UINT64_MAX;
   int best_base = 0, best_mult = 1, best_tbl = 0;
   uint8_t best_map[8] = { 0 };
   uint8_t cur_map[8];

   const int range = max_v - min_v;

   /* For 6-value blocks with extreme 0/1 outliers, also track inner [p0..p5] range. */
   int inner_min = INT_MAX, inner_max = INT_MIN;
   if (six_val && (cnt[6] || cnt[7])) {
      for (int k = 0; k < 6; k++) {
         if (!cnt[k]) continue;
         if (pal[k] < inner_min) inner_min = pal[k];
         if (pal[k] > inner_max) inner_max = pal[k];
      }
   }
   bool has_inner = inner_min < inner_max && (inner_min > min_v || inner_max < max_v);

   for (int t = 0; t < 16; t++) {
      int span = (int)eac_mod_max[t] - (int)eac_mod_min[t];
      int m0 = clamp_i((range + span * 4) / (span * 8), 1, 15);
      int m_lo = range <= 24 ? 0 : (m0 > 1 ? m0 - 1 : 1);
      int m_hi = m0 < 15 ? m0 + 1 : 15;
      for (int m = m_lo; m <= m_hi; m++) {
         int step = m ? (m * 8) : 1;
         int center2 = (min_v - (int)eac_mod_min[t] * step) +
                       (max_v - (int)eac_mod_max[t] * step);
         int base = is_signed ? clamp_i(div_round_nearest(center2, 16), b_lo, b_hi)
                              : clamp_i(div_round_nearest(center2 - 8, 16), b_lo, b_hi);
         uint64_t e = eac_eval_candidate(pal, cnt, base, m, t, is_signed, cur_map);
         if (e < best_err) {
            best_err = e;
            best_base = base;
            best_mult = m;
            best_tbl = t;
            memcpy(best_map, cur_map, 8);
            if (e == 0)
               goto done;
         }
      }
      if (has_inner) {
         /* Fit inner ramp tightly while letting extreme 0/1 endpoints clamp. */
         int irange = inner_max - inner_min;
         int m = clamp_i((irange + (span - 4) * 4) / ((span - 4) * 8), 1, 15);
         int step = m * 8;
         int center2 = (inner_min - (int)eac_mod_table[t][2] * step) +
                       (inner_max - (int)eac_mod_table[t][6] * step);
         int base = is_signed ? clamp_i(div_round_nearest(center2, 16), b_lo, b_hi)
                              : clamp_i(div_round_nearest(center2 - 8, 16), b_lo, b_hi);
         uint64_t e = eac_eval_candidate(pal, cnt, base, m, t, is_signed, cur_map);
         if (e < best_err) {
            best_err = e;
            best_base = base;
            best_mult = m;
            best_tbl = t;
            memcpy(best_map, cur_map, 8);
            if (e == 0)
               goto done;
         }
      }
   }

   /* Local refinement around the winning (base, mult) on best_tbl. */
   {
      int b0 = best_base, m0 = best_mult, t0 = best_tbl;
      for (int dm = -1; dm <= 1; dm++) {
         int m = clamp_i(m0 + dm, 0, 15);
         for (int db = -2; db <= 2; db++) {
            if (dm == 0 && db == 0)
               continue;
            int b = clamp_i(b0 + db, b_lo, b_hi);
            uint64_t e = eac_eval_candidate(pal, cnt, b, m, t0, is_signed, cur_map);
            if (e < best_err) {
               best_err = e;
               best_base = b;
               best_mult = m;
               memcpy(best_map, cur_map, 8);
               if (e == 0)
                  goto done;
            }
         }
      }
   }

done:
   eac_pack_block(out, best_base, best_mult, best_tbl, is_signed, pix_idx, best_map);
}

void
wrapper_bcn_transcode_bc5_to_eac_block(const uint8_t bc[16], uint8_t out[16],
                                       bool is_signed)
{
   wrapper_bcn_transcode_bc4_to_eac_block(bc, out, is_signed);
   wrapper_bcn_transcode_bc4_to_eac_block(bc + 8, out + 8, is_signed);
}

/* =========================================================================
 * BC1 RGB/RGBA -> ETC2 R8G8B8 / ETC2 R8G8B8A1
 * ========================================================================= */

static inline uint32_t
rgb_err2(int r0, int g0, int b0, int r1, int g1, int b1)
{
   int dr = r0 - r1, dg = g0 - g1, db = b0 - b1;
   return (uint32_t)(dr * dr + dg * dg + db * db);
}

static inline int
q5(int v)
{
   return clamp_i((v * 31 + 127) / 255, 0, 31);
}

static inline int
q4(int v)
{
   return clamp_i((v * 15 + 127) / 255, 0, 15);
}

static inline int
e5to8(int v)
{
   return (v << 3) | (v >> 2);
}

static inline int
e4to8(int v)
{
   return (v << 4) | v;
}

static inline void
etc2_pack_indices(uint8_t out[8], const uint8_t sel_rowmajor[16])
{
   uint32_t hi = 0, lo = 0;
   for (int x = 0; x < 4; x++) {
      for (int y = 0; y < 4; y++) {
         uint32_t s = sel_rowmajor[y * 4 + x];
         uint32_t bit = (uint32_t)(y + x * 4);
         hi |= ((s >> 1) & 1u) << bit;
         lo |= (s & 1u) << bit;
      }
   }
   out[4] = (uint8_t)(hi >> 8);
   out[5] = (uint8_t)(hi);
   out[6] = (uint8_t)(lo >> 8);
   out[7] = (uint8_t)(lo);
}

static uint32_t
etc_fit_subblock(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
                 int flip, int sub, int br, int bg, int bb,
                 bool punch_non_opaque, int *best_tbl, uint8_t sel[16])
{
   int coords[8];
   int n = 0;
   for (int y = 0; y < 4; y++) {
      for (int x = 0; x < 4; x++) {
         int s = flip ? (y >= 2) : (x >= 2);
         if (s == sub)
            coords[n++] = y * 4 + x;
      }
   }

   const int16_t (*tables)[4] = punch_non_opaque ? etc_mod_punch : etc_mod_opaque;
   uint32_t best_err = UINT32_MAX;
   int win_t = 0;
   uint8_t win_s[8] = { 0 };

   for (int t = 0; t < 8; t++) {
      int pr[4], pg[4], pb[4];
      for (int j = 0; j < 4; j++) {
         int m = tables[t][j];
         pr[j] = clamp_i(br + m, 0, 255);
         pg[j] = clamp_i(bg + m, 0, 255);
         pb[j] = clamp_i(bb + m, 0, 255);
      }
      uint32_t err = 0;
      uint8_t cur_s[8];
      for (int i = 0; i < 8; i++) {
         int p = coords[i];
         if (punch_non_opaque && pix_trans[p]) {
            cur_s[i] = 2;
            continue;
         }
         int r = pix_rgb[p][0], g = pix_rgb[p][1], b = pix_rgb[p][2];
         uint32_t b_d = UINT32_MAX;
         uint8_t b_j = 0;
         for (int j = 0; j < 4; j++) {
            if (punch_non_opaque && j == 2)
               continue;
            uint32_t d = rgb_err2(r, g, b, pr[j], pg[j], pb[j]);
            if (d < b_d) {
               b_d = d;
               b_j = (uint8_t)j;
            }
         }
         cur_s[i] = b_j;
         err += b_d;
         if (err >= best_err)
            break;
      }
      if (err < best_err) {
         best_err = err;
         win_t = t;
         memcpy(win_s, cur_s, 8);
         if (err == 0)
            break;
      }
   }

   *best_tbl = win_t;
   for (int i = 0; i < 8; i++)
      sel[coords[i]] = win_s[i];
   return best_err;
}

static void
etc_subblock_mean(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
                  int flip, int sub, bool skip_trans, int mean[3], int *count)
{
   int sr = 0, sg = 0, sb = 0, cnt = 0;
   for (int y = 0; y < 4; y++) {
      for (int x = 0; x < 4; x++) {
         int s = flip ? (y >= 2) : (x >= 2);
         if (s != sub)
            continue;
         int p = y * 4 + x;
         if (skip_trans && pix_trans[p])
            continue;
         sr += pix_rgb[p][0];
         sg += pix_rgb[p][1];
         sb += pix_rgb[p][2];
         cnt++;
      }
   }
   *count = cnt;
   if (cnt > 0) {
      mean[0] = (sr + cnt / 2) / cnt;
      mean[1] = (sg + cnt / 2) / cnt;
      mean[2] = (sb + cnt / 2) / cnt;
   } else {
      mean[0] = mean[1] = mean[2] = 0;
   }
}

static void
etc_subblock_refined_mean(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
                          int flip, int sub, bool punch_non_opaque,
                          int tbl, const uint8_t sel[16], int out_mean[3])
{
   const int16_t (*tables)[4] = punch_non_opaque ? etc_mod_punch : etc_mod_opaque;
   int sr = 0, sg = 0, sb = 0, cnt = 0;
   for (int y = 0; y < 4; y++) {
      for (int x = 0; x < 4; x++) {
         int s = flip ? (y >= 2) : (x >= 2);
         if (s != sub)
            continue;
         int p = y * 4 + x;
         if (punch_non_opaque && pix_trans[p])
            continue;
         int m = tables[tbl][sel[p]];
         sr += pix_rgb[p][0] - m;
         sg += pix_rgb[p][1] - m;
         sb += pix_rgb[p][2] - m;
         cnt++;
      }
   }
   if (cnt > 0) {
      out_mean[0] = clamp_i(div_round_nearest(sr, cnt), 0, 255);
      out_mean[1] = clamp_i(div_round_nearest(sg, cnt), 0, 255);
      out_mean[2] = clamp_i(div_round_nearest(sb, cnt), 0, 255);
   }
}

static uint32_t
etc_try_diff(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
             int flip, bool opaque_bit, uint8_t out[8])
{
   bool punch_non_opaque = !opaque_bit;
   int m0[3], m1[3], c0 = 0, c1 = 0;
   etc_subblock_mean(pix_rgb, pix_trans, flip, 0, punch_non_opaque, m0, &c0);
   etc_subblock_mean(pix_rgb, pix_trans, flip, 1, punch_non_opaque, m1, &c1);
   if (c0 == 0 && c1 > 0) memcpy(m0, m1, sizeof(m0));
   if (c1 == 0 && c0 > 0) memcpy(m1, m0, sizeof(m1));

   uint32_t best_err = UINT32_MAX;
   int best_b0[3] = { 0 }, best_d[3] = { 0 }, best_t0 = 0, best_t1 = 0;
   uint8_t best_sel[16] = { 0 };

   for (int pass = 0; pass < 2; pass++) {
      int b0[3], b1[3], d[3];
      for (int ch = 0; ch < 3; ch++) {
         int q0 = q5(m0[ch]);
         int q1 = q5(m1[ch]);
         int diff = q1 - q0;
         if (diff > 3) {
            int mid = (q0 + q1) / 2;
            q0 = clamp_i(mid - 1, 0, 28);
            q1 = q0 + 3;
         } else if (diff < -4) {
            int mid = (q0 + q1) / 2;
            q0 = clamp_i(mid + 2, 4, 31);
            q1 = q0 - 4;
         }
         b0[ch] = q0;
         b1[ch] = q1;
         d[ch] = q1 - q0;
      }

      int t0 = 0, t1 = 0;
      uint8_t sel[16];
      uint32_t e0 = etc_fit_subblock(pix_rgb, pix_trans, flip, 0,
                                     e5to8(b0[0]), e5to8(b0[1]), e5to8(b0[2]),
                                     punch_non_opaque, &t0, sel);
      uint32_t e1 = etc_fit_subblock(pix_rgb, pix_trans, flip, 1,
                                     e5to8(b1[0]), e5to8(b1[1]), e5to8(b1[2]),
                                     punch_non_opaque, &t1, sel);
      uint32_t tot = e0 + e1;
      if (tot < best_err) {
         best_err = tot;
         memcpy(best_b0, b0, sizeof(b0));
         memcpy(best_d, d, sizeof(d));
         best_t0 = t0;
         best_t1 = t1;
         memcpy(best_sel, sel, 16);
         if (tot == 0)
            break;
      }
      if (pass == 0) {
         if (c0 > 0) etc_subblock_refined_mean(pix_rgb, pix_trans, flip, 0, punch_non_opaque, t0, sel, m0);
         if (c1 > 0) etc_subblock_refined_mean(pix_rgb, pix_trans, flip, 1, punch_non_opaque, t1, sel, m1);
         if (c0 == 0 && c1 > 0) memcpy(m0, m1, sizeof(m0));
         if (c1 == 0 && c0 > 0) memcpy(m1, m0, sizeof(m1));
      }
   }

   out[0] = (uint8_t)((best_b0[0] << 3) | (best_d[0] & 7));
   out[1] = (uint8_t)((best_b0[1] << 3) | (best_d[1] & 7));
   out[2] = (uint8_t)((best_b0[2] << 3) | (best_d[2] & 7));
   out[3] = (uint8_t)((best_t0 << 5) | (best_t1 << 2) | (opaque_bit ? 2 : 0) | (flip & 1));
   etc2_pack_indices(out, best_sel);
   return best_err;
}

static uint32_t
etc_try_indiv(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
              int flip, uint8_t out[8])
{
   int m0[3], m1[3], c0 = 0, c1 = 0;
   etc_subblock_mean(pix_rgb, pix_trans, flip, 0, false, m0, &c0);
   etc_subblock_mean(pix_rgb, pix_trans, flip, 1, false, m1, &c1);

   uint32_t best_err = UINT32_MAX;
   int best_b0[3] = { 0 }, best_b1[3] = { 0 }, best_t0 = 0, best_t1 = 0;
   uint8_t best_sel[16] = { 0 };

   for (int pass = 0; pass < 2; pass++) {
      int b0[3], b1[3];
      for (int ch = 0; ch < 3; ch++) {
         b0[ch] = q4(m0[ch]);
         b1[ch] = q4(m1[ch]);
      }

      int t0 = 0, t1 = 0;
      uint8_t sel[16];
      uint32_t e0 = etc_fit_subblock(pix_rgb, pix_trans, flip, 0,
                                     e4to8(b0[0]), e4to8(b0[1]), e4to8(b0[2]),
                                     false, &t0, sel);
      uint32_t e1 = etc_fit_subblock(pix_rgb, pix_trans, flip, 1,
                                     e4to8(b1[0]), e4to8(b1[1]), e4to8(b1[2]),
                                     false, &t1, sel);
      uint32_t tot = e0 + e1;
      if (tot < best_err) {
         best_err = tot;
         memcpy(best_b0, b0, sizeof(b0));
         memcpy(best_b1, b1, sizeof(b1));
         best_t0 = t0;
         best_t1 = t1;
         memcpy(best_sel, sel, 16);
         if (tot == 0)
            break;
      }
      if (pass == 0) {
         etc_subblock_refined_mean(pix_rgb, pix_trans, flip, 0, false, t0, sel, m0);
         etc_subblock_refined_mean(pix_rgb, pix_trans, flip, 1, false, t1, sel, m1);
      }
   }

   out[0] = (uint8_t)((best_b0[0] << 4) | best_b1[0]);
   out[1] = (uint8_t)((best_b0[1] << 4) | best_b1[1]);
   out[2] = (uint8_t)((best_b0[2] << 4) | best_b1[2]);
   out[3] = (uint8_t)((best_t0 << 5) | (best_t1 << 2) | (flip & 1)); /* diffbit = 0 */
   etc2_pack_indices(out, best_sel);
   return best_err;
}

static uint32_t
etc_eval_4palette(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
                  const int paint[4][3], bool punch_non_opaque, uint8_t sel[16])
{
   uint32_t err = 0;
   for (int p = 0; p < 16; p++) {
      if (punch_non_opaque && pix_trans[p]) {
         sel[p] = 2;
         continue;
      }
      int r = pix_rgb[p][0], g = pix_rgb[p][1], b = pix_rgb[p][2];
      uint32_t b_d = UINT32_MAX;
      uint8_t b_j = 0;
      for (int j = 0; j < 4; j++) {
         if (punch_non_opaque && j == 2)
            continue;
         uint32_t d = rgb_err2(r, g, b, paint[j][0], paint[j][1], paint[j][2]);
         if (d < b_d) {
            b_d = d;
            b_j = (uint8_t)j;
         }
      }
      sel[p] = b_j;
      err += b_d;
   }
   return err;
}

static uint32_t
etc_try_t_mode(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
               const int c0_rgb[3], const int c1_rgb[3],
               bool opaque_bit, uint8_t out[8])
{
   bool punch_non_opaque = !opaque_bit;
   int r1 = q4(c0_rgb[0]), g1 = q4(c0_rgb[1]), b1 = q4(c0_rgb[2]);
   int r2 = q4(c1_rgb[0]), g2 = q4(c1_rgb[1]), b2 = q4(c1_rgb[2]);
   int R1 = e4to8(r1), G1 = e4to8(g1), B1 = e4to8(b1);
   int R2 = e4to8(r2), G2 = e4to8(g2), B2 = e4to8(b2);

   uint32_t best_err = UINT32_MAX;
   int best_di = 0;
   uint8_t best_sel[16] = { 0 }, cur_sel[16];

   for (int di = 0; di < 8; di++) {
      int dist = etc2_dist[di];
      int paint[4][3] = {
         { R1, G1, B1 },
         { clamp_i(R2 + dist, 0, 255), clamp_i(G2 + dist, 0, 255), clamp_i(B2 + dist, 0, 255) },
         { R2, G2, B2 },
         { clamp_i(R2 - dist, 0, 255), clamp_i(G2 - dist, 0, 255), clamp_i(B2 - dist, 0, 255) },
      };
      uint32_t e = etc_eval_4palette(pix_rgb, pix_trans, paint, punch_non_opaque, cur_sel);
      if (e < best_err) {
         best_err = e;
         best_di = di;
         memcpy(best_sel, cur_sel, 16);
         if (e == 0)
            break;
      }
   }

   /* Encode T-mode header with guaranteed R + dR overflow. */
   uint32_t r1a = (uint32_t)(r1 >> 2) & 3u;
   uint32_t r1b = (uint32_t)r1 & 3u;
   out[0] = (r1a + r1b < 4u) ? (uint8_t)((r1a << 3) | 4u | r1b)
                             : (uint8_t)(0xE0u | (r1a << 3) | r1b);
   out[1] = (uint8_t)((g1 << 4) | b1);
   out[2] = (uint8_t)((r2 << 4) | g2);
   out[3] = (uint8_t)((b2 << 4) | (((best_di >> 1) & 3) << 2) |
                      (opaque_bit ? 2 : 0) | (best_di & 1));
   etc2_pack_indices(out, best_sel);
   return best_err;
}

static uint32_t
etc_try_h_mode(const uint8_t pix_rgb[16][3], const uint8_t pix_trans[16],
               const int c0_rgb[3], const int c1_rgb[3],
               bool opaque_bit, uint8_t out[8])
{
   bool punch_non_opaque = !opaque_bit;
   int r1 = q4(c0_rgb[0]), g1 = q4(c0_rgb[1]), b1 = q4(c0_rgb[2]);
   int r2 = q4(c1_rgb[0]), g2 = q4(c1_rgb[1]), b2 = q4(c1_rgb[2]);

   uint32_t best_err = UINT32_MAX;
   int best_di = 0;
   int win_r1 = r1, win_g1 = g1, win_b1 = b1;
   int win_r2 = r2, win_g2 = g2, win_b2 = b2;
   uint8_t best_sel[16] = { 0 }, cur_sel[16];

   int orders = opaque_bit ? 2 : 1;
   for (int ord = 0; ord < orders; ord++) {
      int ar = ord ? r2 : r1, ag = ord ? g2 : g1, ab = ord ? b2 : b1;
      int br = ord ? r1 : r2, bg = ord ? g1 : g2, bb = ord ? b1 : b2;
      int R1 = e4to8(ar), G1 = e4to8(ag), B1 = e4to8(ab);
      int R2 = e4to8(br), G2 = e4to8(bg), B2 = e4to8(bb);
      int v1 = (R1 << 16) | (G1 << 8) | B1;
      int v2 = (R2 << 16) | (G2 << 8) | B2;
      int lsb = v1 >= v2 ? 1 : 0;

      for (int di = lsb; di < 8; di += 2) {
         int dist = etc2_dist[di];
         int paint[4][3] = {
            { clamp_i(R1 + dist, 0, 255), clamp_i(G1 + dist, 0, 255), clamp_i(B1 + dist, 0, 255) },
            { clamp_i(R1 - dist, 0, 255), clamp_i(G1 - dist, 0, 255), clamp_i(B1 - dist, 0, 255) },
            { clamp_i(R2 + dist, 0, 255), clamp_i(G2 + dist, 0, 255), clamp_i(B2 + dist, 0, 255) },
            { clamp_i(R2 - dist, 0, 255), clamp_i(G2 - dist, 0, 255), clamp_i(B2 - dist, 0, 255) },
         };
         uint32_t e = etc_eval_4palette(pix_rgb, pix_trans, paint, punch_non_opaque, cur_sel);
         if (e < best_err) {
            best_err = e;
            best_di = di;
            win_r1 = ar; win_g1 = ag; win_b1 = ab;
            win_r2 = br; win_g2 = bg; win_b2 = bb;
            memcpy(best_sel, cur_sel, 16);
         }
      }
   }

   /* Encode H-mode header: R + dR must NOT overflow; G + dG MUST overflow. */
   uint32_t g1a = (uint32_t)(win_g1 >> 1) & 7u;
   uint32_t g1b = (uint32_t)win_g1 & 1u;
   uint32_t b1a = (uint32_t)(win_b1 >> 3) & 1u;
   uint32_t b1b_hi = (uint32_t)(win_b1 >> 1) & 3u;
   uint32_t b1b_lo = (uint32_t)win_b1 & 1u;

   out[0] = (uint8_t)(((g1a >= 4u) ? 0x80u : 0u) | ((uint32_t)win_r1 << 3) | g1a);
   uint32_t hi2 = (g1b << 1) | b1a;
   out[1] = (hi2 + b1b_hi < 4u) ? (uint8_t)((hi2 << 3) | 4u | b1b_hi)
                                : (uint8_t)(0xE0u | (hi2 << 3) | b1b_hi);
   out[2] = (uint8_t)((b1b_lo << 7) | ((uint32_t)win_r2 << 3) | ((uint32_t)win_g2 >> 1));
   out[3] = (uint8_t)((((uint32_t)win_g2 & 1u) << 7) | ((uint32_t)win_b2 << 3) |
                      ((best_di & 4) ? 4u : 0u) | (opaque_bit ? 2u : 0u) |
                      ((best_di & 2) ? 1u : 0u));
   etc2_pack_indices(out, best_sel);
   return best_err;
}

static uint32_t
etc_try_planar(const uint8_t pix_rgb[16][3], uint8_t out[8])
{
   int O[3], H[3], V[3];
   int O8[3], H8[3], V8[3];
   const int bits[3] = { 6, 7, 6 };
   const int maxv[3] = { 63, 127, 63 };

   for (int ch = 0; ch < 3; ch++) {
      int sum = 0, sx = 0, sy = 0;
      for (int y = 0; y < 4; y++) {
         int dy = 2 * y - 3;
         for (int x = 0; x < 4; x++) {
            int v = pix_rgb[y * 4 + x][ch];
            sum += v;
            sx += v * (2 * x - 3);
            sy += v * dy;
         }
      }
      int o = clamp_i(div_round_nearest(5 * sum - 3 * sx - 3 * sy, 80), 0, 255);
      int h = clamp_i(div_round_nearest(5 * sum + 5 * sx - 3 * sy, 80), 0, 255);
      int v = clamp_i(div_round_nearest(5 * sum - 3 * sx + 5 * sy, 80), 0, 255);
      int mv = maxv[ch];
      O[ch] = clamp_i((o * mv + 127) / 255, 0, mv);
      H[ch] = clamp_i((h * mv + 127) / 255, 0, mv);
      V[ch] = clamp_i((v * mv + 127) / 255, 0, mv);
      if (bits[ch] == 6) {
         O8[ch] = (O[ch] << 2) | (O[ch] >> 4);
         H8[ch] = (H[ch] << 2) | (H[ch] >> 4);
         V8[ch] = (V[ch] << 2) | (V[ch] >> 4);
      } else {
         O8[ch] = (O[ch] << 1) | (O[ch] >> 6);
         H8[ch] = (H[ch] << 1) | (H[ch] >> 6);
         V8[ch] = (V[ch] << 1) | (V[ch] >> 6);
      }
   }

   uint32_t err = 0;
   for (int y = 0; y < 4; y++) {
      for (int x = 0; x < 4; x++) {
         int p = y * 4 + x;
         int r = clamp_i((x * (H8[0] - O8[0]) + y * (V8[0] - O8[0]) + 4 * O8[0] + 2) >> 2, 0, 255);
         int g = clamp_i((x * (H8[1] - O8[1]) + y * (V8[1] - O8[1]) + 4 * O8[1] + 2) >> 2, 0, 255);
         int b = clamp_i((x * (H8[2] - O8[2]) + y * (V8[2] - O8[2]) + 4 * O8[2] + 2) >> 2, 0, 255);
         err += rgb_err2(pix_rgb[p][0], pix_rgb[p][1], pix_rgb[p][2], r, g, b);
      }
   }

   /* Pack Planar header: R+dR in [0,31], G+dG in [0,31], B+dB overflows, diff/opaque=1. */
   uint32_t ro = (uint32_t)O[0], go = (uint32_t)O[1], bo = (uint32_t)O[2];
   uint32_t rh = (uint32_t)H[0], gh = (uint32_t)H[1], bh = (uint32_t)H[2];
   uint32_t rv = (uint32_t)V[0], gv = (uint32_t)V[1], bv = (uint32_t)V[2];

   uint32_t b0 = (ro << 1) | (go >> 6);
   if ((b0 & 7u) >= 4u) b0 |= 0x80u;
   uint32_t b1 = ((go & 0x3fu) << 1) | (bo >> 5);
   if ((b1 & 7u) >= 4u) b1 |= 0x80u;
   uint32_t hi2 = (bo >> 3) & 3u;
   uint32_t lo2 = (bo >> 1) & 3u;
   uint32_t b2 = (hi2 + lo2 < 4u) ? ((hi2 << 3) | 4u | lo2)
                                  : (0xE0u | (hi2 << 3) | lo2);

   out[0] = (uint8_t)b0;
   out[1] = (uint8_t)b1;
   out[2] = (uint8_t)b2;
   out[3] = (uint8_t)(((bo & 1u) << 7) | ((rh & 0x3eu) << 1) | 2u | (rh & 1u));
   out[4] = (uint8_t)((gh << 1) | (bh >> 5));
   out[5] = (uint8_t)(((bh & 0x1fu) << 3) | (rv >> 3));
   out[6] = (uint8_t)(((rv & 7u) << 5) | (gv >> 2));
   out[7] = (uint8_t)(((gv & 3u) << 6) | bv);
   return err;
}

void
wrapper_bcn_transcode_bc1_to_etc2_block(const uint8_t bc[8], uint8_t out[8],
                                        bool punchthrough)
{
   uint32_t c0 = (uint32_t)bc[0] | ((uint32_t)bc[1] << 8);
   uint32_t c1 = (uint32_t)bc[2] | ((uint32_t)bc[3] << 8);
   uint32_t bits = (uint32_t)bc[4] | ((uint32_t)bc[5] << 8) |
                   ((uint32_t)bc[6] << 16) | ((uint32_t)bc[7] << 24);

   int pal[4][3];
   uint8_t pal_trans[4] = { 0, 0, 0, 0 };

   int r0 = (int)((c0 >> 11) & 31u); r0 = (r0 << 3) | (r0 >> 2);
   int g0 = (int)((c0 >> 5) & 63u);  g0 = (g0 << 2) | (g0 >> 4);
   int b0 = (int)(c0 & 31u);         b0 = (b0 << 3) | (b0 >> 2);
   int r1 = (int)((c1 >> 11) & 31u); r1 = (r1 << 3) | (r1 >> 2);
   int g1 = (int)((c1 >> 5) & 63u);  g1 = (g1 << 2) | (g1 >> 4);
   int b1 = (int)(c1 & 31u);         b1 = (b1 << 3) | (b1 >> 2);

   pal[0][0] = r0; pal[0][1] = g0; pal[0][2] = b0;
   pal[1][0] = r1; pal[1][1] = g1; pal[1][2] = b1;

   if (c0 > c1) {
      pal[2][0] = (2 * r0 + r1 + 1) / 3;
      pal[2][1] = (2 * g0 + g1 + 1) / 3;
      pal[2][2] = (2 * b0 + b1 + 1) / 3;
      pal[3][0] = (r0 + 2 * r1 + 1) / 3;
      pal[3][1] = (g0 + 2 * g1 + 1) / 3;
      pal[3][2] = (b0 + 2 * b1 + 1) / 3;
   } else {
      pal[2][0] = (r0 + r1) / 2;
      pal[2][1] = (g0 + g1) / 2;
      pal[2][2] = (b0 + b1) / 2;
      pal[3][0] = 0; pal[3][1] = 0; pal[3][2] = 0;
      if (punchthrough)
         pal_trans[3] = 1;
   }

   uint8_t pix_rgb[16][3];
   uint8_t pix_trans[16];
   bool has_trans = false;
   bool all_same = true;
   uint32_t first_idx = bits & 3u;

   for (int i = 0; i < 16; i++) {
      uint32_t k = (bits >> (2 * i)) & 3u;
      if (k != first_idx)
         all_same = false;
      pix_rgb[i][0] = (uint8_t)pal[k][0];
      pix_rgb[i][1] = (uint8_t)pal[k][1];
      pix_rgb[i][2] = (uint8_t)pal[k][2];
      pix_trans[i] = pal_trans[k];
      if (pal_trans[k])
         has_trans = true;
   }

   /* Fast constant-block path: test Planar (6-7-6 exact G) vs Diff (exact 5-bit R/B). */
   if (all_same) {
      if (has_trans) {
         out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 0;
         out[4] = 0xff; out[5] = 0xff; out[6] = 0x00; out[7] = 0x00;
         return;
      }
      uint8_t pblk[8], dblk[8];
      uint32_t ep = etc_try_planar(pix_rgb, pblk);
      if (ep == 0) {
         memcpy(out, pblk, 8);
         return;
      }
      uint32_t ed = etc_try_diff(pix_rgb, pix_trans, 0, true, dblk);
      memcpy(out, ed < ep ? dblk : pblk, 8);
      return;
   }

   uint32_t best_err = UINT32_MAX;
   uint8_t best_blk[8], cur_blk[8];
   bool opaque_bit = !has_trans;

   /* 1. Differential mode (both vertical 2x4 and horizontal 4x2). */
   for (int flip = 0; flip < 2; flip++) {
      uint32_t e = etc_try_diff(pix_rgb, pix_trans, flip, opaque_bit, cur_blk);
      if (e < best_err) {
         best_err = e;
         memcpy(best_blk, cur_blk, 8);
         if (e == 0) goto done;
      }
   }

   /* 2. Individual mode (only valid for opaque ETC2_R8G8B8, not ETC2_R8G8B8A1). */
   if (!punchthrough) {
      for (int flip = 0; flip < 2; flip++) {
         uint32_t e = etc_try_indiv(pix_rgb, pix_trans, flip, cur_blk);
         if (e < best_err) {
            best_err = e;
            memcpy(best_blk, cur_blk, 8);
            if (e == 0) goto done;
         }
      }
   }

   /* 3. T-mode and H-mode (4-color global palettes, natural fit for BC1). */
   if (!has_trans) {
      int mid01[3] = { (pal[0][0] + pal[1][0]) / 2,
                       (pal[0][1] + pal[1][1]) / 2,
                       (pal[0][2] + pal[1][2]) / 2 };
      int mid02[3] = { (pal[0][0] + pal[2][0]) / 2,
                       (pal[0][1] + pal[2][1]) / 2,
                       (pal[0][2] + pal[2][2]) / 2 };
      int mid13[3] = { (pal[1][0] + pal[3][0]) / 2,
                       (pal[1][1] + pal[3][1]) / 2,
                       (pal[1][2] + pal[3][2]) / 2 };

      uint32_t e;
      e = etc_try_t_mode(pix_rgb, pix_trans, pal[0], mid13, true, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_t_mode(pix_rgb, pix_trans, pal[1], mid02, true, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_t_mode(pix_rgb, pix_trans, pal[0], pal[3], true, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_t_mode(pix_rgb, pix_trans, pal[1], pal[2], true, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      if (c0 <= c1) {
         e = etc_try_t_mode(pix_rgb, pix_trans, pal[3], mid01, true, cur_blk);
         if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }
      }

      e = etc_try_h_mode(pix_rgb, pix_trans, mid02, mid13, true, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_h_mode(pix_rgb, pix_trans, pal[0], pal[1], true, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      /* 4. Planar mode (smooth gradients). */
      e = etc_try_planar(pix_rgb, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); }
   } else {
      int mid02[3] = { (pal[0][0] + pal[2][0]) / 2,
                       (pal[0][1] + pal[2][1]) / 2,
                       (pal[0][2] + pal[2][2]) / 2 };
      int mid12[3] = { (pal[1][0] + pal[2][0]) / 2,
                       (pal[1][1] + pal[2][1]) / 2,
                       (pal[1][2] + pal[2][2]) / 2 };
      uint32_t e;

      e = etc_try_t_mode(pix_rgb, pix_trans, pal[2], pal[2], false, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_t_mode(pix_rgb, pix_trans, pal[0], mid12, false, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_t_mode(pix_rgb, pix_trans, pal[1], mid02, false, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_h_mode(pix_rgb, pix_trans, mid02, pal[1], false, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); if (e == 0) goto done; }

      e = etc_try_h_mode(pix_rgb, pix_trans, mid12, pal[0], false, cur_blk);
      if (e < best_err) { best_err = e; memcpy(best_blk, cur_blk, 8); }
   }

done:
   memcpy(out, best_blk, 8);
}

void
wrapper_bcn_transcode_etc2_rows(const uint8_t *src, uint8_t *dst,
                                int block_x, int block_x_src,
                                int by0, int by1, VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
      for (int by = by0; by < by1; by++) {
         const uint8_t *srow = src + (size_t)by * block_x_src * 8;
         uint8_t *drow = dst + (size_t)by * block_x * 8;
         for (int bx = 0; bx < block_x; bx++)
            wrapper_bcn_transcode_bc1_to_etc2_block(srow + (size_t)bx * 8,
                                                    drow + (size_t)bx * 8, false);
      }
      break;
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
      for (int by = by0; by < by1; by++) {
         const uint8_t *srow = src + (size_t)by * block_x_src * 8;
         uint8_t *drow = dst + (size_t)by * block_x * 8;
         for (int bx = 0; bx < block_x; bx++)
            wrapper_bcn_transcode_bc1_to_etc2_block(srow + (size_t)bx * 8,
                                                    drow + (size_t)bx * 8, true);
      }
      break;
   case VK_FORMAT_BC4_UNORM_BLOCK:
      for (int by = by0; by < by1; by++) {
         const uint8_t *srow = src + (size_t)by * block_x_src * 8;
         uint8_t *drow = dst + (size_t)by * block_x * 8;
         for (int bx = 0; bx < block_x; bx++)
            wrapper_bcn_transcode_bc4_to_eac_block(srow + (size_t)bx * 8,
                                                   drow + (size_t)bx * 8, false);
      }
      break;
   case VK_FORMAT_BC4_SNORM_BLOCK:
      for (int by = by0; by < by1; by++) {
         const uint8_t *srow = src + (size_t)by * block_x_src * 8;
         uint8_t *drow = dst + (size_t)by * block_x * 8;
         for (int bx = 0; bx < block_x; bx++)
            wrapper_bcn_transcode_bc4_to_eac_block(srow + (size_t)bx * 8,
                                                   drow + (size_t)bx * 8, true);
      }
      break;
   case VK_FORMAT_BC5_UNORM_BLOCK:
      for (int by = by0; by < by1; by++) {
         const uint8_t *srow = src + (size_t)by * block_x_src * 16;
         uint8_t *drow = dst + (size_t)by * block_x * 16;
         for (int bx = 0; bx < block_x; bx++)
            wrapper_bcn_transcode_bc5_to_eac_block(srow + (size_t)bx * 16,
                                                   drow + (size_t)bx * 16, false);
      }
      break;
   case VK_FORMAT_BC5_SNORM_BLOCK:
      for (int by = by0; by < by1; by++) {
         const uint8_t *srow = src + (size_t)by * block_x_src * 16;
         uint8_t *drow = dst + (size_t)by * block_x * 16;
         for (int bx = 0; bx < block_x; bx++)
            wrapper_bcn_transcode_bc5_to_eac_block(srow + (size_t)bx * 16,
                                                   drow + (size_t)bx * 16, true);
      }
      break;
   default:
      break;
   }
}
