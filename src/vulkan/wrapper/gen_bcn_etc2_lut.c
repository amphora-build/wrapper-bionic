/*
 * Host-side table builder for BC1/4/5 transcoding.
 * Copyright 2026 Amphora Contributors
 * SPDX-License-Identifier: MIT
 */
#include "wrapper_bcn_etc2_lut.h"

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static uint32_t lut[ETC_WORDS + EAC_WORDS];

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
   {  -4,  -6,  -8, -9,   3,  5,  7,  8 },
   {  -3,  -5,  -7, -9,   2,  4,  6,  8 },
};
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
static const int16_t etc2_dist[8] = { 3, 6, 11, 16, 23, 32, 41, 64 };

static inline int
clamp_i(int v, int lo, int hi)
{
   return v < lo ? lo : (v > hi ? hi : v);
}

/* Force overflow in exactly the channel identifying T, H or Planar. */
static unsigned
overflow(unsigned hi, unsigned lo)
{
   return (hi + lo < 4 ? 4u : 0xe0u) | hi << 3 | lo;
}

static void
planar(uint32_t *out, const int o[3], const int h[3], const int v[3])
{
   unsigned r = o[0] * 2 + (o[1] >> 6);
   unsigned g = (o[1] & 63) * 2 + (o[2] >> 5);
   r |= (r & 4) << 5;
   g |= (g & 4) << 5;
   unsigned b = overflow((o[2] >> 3) & 3, (o[2] >> 1) & 3);
   unsigned rh = (o[2] & 1) << 7 | (h[0] & 62) << 1 | 2 | (h[0] & 1);
   out[0] = r | g << 8 | b << 16 | rh << 24;
   out[1] = h[1] * 2u | h[2] >> 5 | (h[2] & 31) << 11 | (v[0] >> 3) << 8 |
            (v[0] & 7) << 21 | (v[1] >> 2) << 16 | (uint32_t)(v[1] & 3) << 30 |
            (uint32_t)v[2] << 24;
}

static int
expand(int q, int channel)
{
   return channel == 1 ? (q << 1 | q >> 6) : (q << 2 | q >> 4);
}

static void
constant_block(int x)
{
   uint32_t *out = lut + 2 * x;
   int rgb[] = { ((x >> 11) * 255 + 15) / 31, (((x >> 5) & 63) * 255 + 31) / 63,
                 ((x & 31) * 255 + 15) / 31 };
   int q[3], best = 0;
   for (int c = 0; c < 3; c++) {
      int error = INT_MAX;
      for (int i = 0; i <= (c == 1 ? 127 : 63); i++) {
         int d = expand(i, c) - rgb[c];
         if (d * d < error) {
            error = d * d;
            q[c] = i;
         }
      }
      best += error;
   }
   planar(out, q, q, q);

   for (int t = 0; t < 8 && best; t++) {
      for (int j = 0; j < 4; j++) {
         int error = 0;
         for (int c = 0; c < 3; c++) {
            int min_error = INT_MAX;
            for (int i = 0; i < 32; i++) {
               int d = clamp_i((i << 3 | i >> 2) + etc_mod_opaque[t][j], 0, 255) - rgb[c];
               if (d * d < min_error) {
                  min_error = d * d;
                  q[c] = i;
               }
            }
            error += min_error;
         }
         if (error < best) {
            best = error;
            out[0] = q[0] << 3 | q[1] << 11 | q[2] << 19 | (36u * t + 2) << 24;
            out[1] = (j & 2 ? 0xffffu : 0) | (j & 1 ? 0xffff0000u : 0);
         }
      }
   }
   /* ETC bit 33 lives in byte 3, bit 1, in memory. */
   if (!(out[0] & (2u << 24)))
      abort();
}

static uint32_t
pair(int a, int b)
{
   return (uint16_t)a | (uint32_t)b << 16;
}

static void
etc_tables(void)
{
   for (int i = 0; i < 4096; i++) {
      unsigned r = i >> 8, g = (i >> 4) & 15, b = i & 15;
      uint32_t *p = lut + ETC_HEADERS + i;
      p[0] = overflow(r >> 2, r & 3) | g << 12 | b << 8;
      p[4096] = r << 20 | g << 16 | b << 28;
      p[8192] = (g & 8) << 4 | r << 3 | g >> 1 |
                overflow((g & 1) * 2 + (b >> 3), (b >> 1) & 3) << 8 | (b & 1) << 23;
      p[12288] = r << 19 | (g >> 1) << 16 | (g & 1) << 31 | b << 27;
   }

   /* Each pair of digits names the two BC palette entries to average
    * for a base. Columns: four colours, punchthrough, three + black. */
   static const char *const seeds[2][3] = {
      { "0033" "1122", "2222" "0012" "1102" "0011" "1100",
        "0013" "1102" "0033" "1122" "3301" "0011" "1100" },
      { "0213" "1302" "0011" "1100", "0211" "1200" "0011" "1100",
        "0213" "1302" "0011" "1100" },
   };
   unsigned cur = ETC_CANDIDATES;
   for (int mode = 0; mode < 3; mode++) {
      for (int kind = 0; kind < 3; kind++) {
         uint32_t *range = lut + ETC_RANGES + mode * 6 + kind * 2;
         range[0] = cur;
         if (mode == 2) {
            for (int t = 0; t < 8; t++) {
               if (t == 5 || t == 7)
                  continue;
               int a = kind == 1 ? 0 : etc_mod_opaque[t][0], b = etc_mod_opaque[t][1];
               lut[cur++] = t;
               lut[cur++] = pair(a, b);
               lut[cur++] = pair(-a, -b);
            }
         } else {
            for (const char *s = seeds[mode][kind]; *s; s += 4) {
               unsigned code = 0;
               for (int i = 0; i < 4; i++)
                  code |= (s[i] - '0') << (2 * i);
               for (unsigned di = 0; di < 8; di++) {
                  int d = etc2_dist[di];
                  unsigned bits = mode ? (di & 4) | ((di & 2) >> 1) : (di & 6) << 1 | (di & 1);
                  lut[cur++] = code | (di & 1) << 8 | bits << 24;
                  lut[cur++] = mode ? pair(d, -d) : pair(0, d);
                  lut[cur++] = pair(mode ? d : 0, -d);
               }
            }
         }
         range[1] = cur;
      }
   }
   if (cur > ETC_PLANAR)
      abort();

   /* Scatter each quantized channel independently. Only origin blue
    * contributes the blue overflow marker. */
   for (int c = 0; c < 3; c++) {
      for (int point = 0; point < 3; point++) {
         for (int v = 0; v < 256; v++) {
            int p[3][3] = { 0 };
            int q = (v * (c == 1 ? 127 : 63) + 127) / 255;
            p[point][c] = q;
            uint32_t *out = lut + ETC_PLANAR + 3 * ((3 * c + point) * 256 + v);
            planar(out, p[0], p[1], p[2]);
            if (c != 2 || point != 0)
               out[0] &= ~0xff0000u;
            out[2] = expand(q, c);
         }
      }
   }
}

/* Minimize equal-weight SSE over the ramp and the requested special levels.
 * Keep targets rational (denominator den). An endpoint alone cannot miss by
 * more than sqrt(best), which bounds the base search for each (table, step). */
static void
eac_ramp(int a, int b, int sign, int mask)
{
   const int limit = sign ? 1023 : 2047, low = sign ? -1023 : 0;
   const int bias = sign ? 0 : 4, steps = a > b ? 7 : 5;
   const int den = steps * (sign ? 127 : 255);
   int target[8], order[] = { 0, 1, 2, 3, 4, 5, 6, 7 };
   int count = steps + 1;
   for (int i = 0; i <= steps; i++)
      target[i == 0 ? 0 : i == steps ? 1 : i + 1] = limit * (a * (steps - i) + b * i);
   if (steps == 5) {
      target[6] = low * den;
      target[7] = limit * den;
      for (int i = 0; i < 2; i++) {
         if (mask & (1 << i)) {
            order[count++] = i;
            order[i] = 6 + i;
         }
      }
   }
   int min_target = target[order[a > b ? 1 : 0]] / den;
   int max_target = target[order[a > b ? 0 : 1]] / den;
   uint32_t *out = lut + ETC_WORDS + 2 * eac_record_index(a, b, sign, mask);
   int64_t best = INT64_MAX;
   int radius = 2048;
   int initial = (max_target - min_target + 80) / 160;
   for (int i = 0; i < 16; i++) {
      int mult = (initial + i) & 15, step = mult ? 8 * mult : 1;
      for (int t = 0; t < 16; t++) {
         const int8_t *mod = eac_mod_table[t];
         int first = (max_target - radius - step * mod[7] - bias) / 8;
         int last = (min_target + radius - step * mod[3] - bias) / 8;
         if (first < -127 * sign)
            first = -127 * sign;
         if (last > (sign ? 127 : 255))
            last = sign ? 127 : 255;
         for (int base = first; base <= last; base++) {
            int v[8];
            for (int j = 0; j < 8; j++)
               v[j] = clamp_i(8 * base + bias + step * mod[j], low, limit) * den;
            int64_t err = 0;
            for (int z = 0; z < count; z++) {
               int x = target[order[z]], d = INT_MAX;
               for (int j = 0; j < 8; j++) {
                  int delta = abs(v[j] - x);
                  if (delta < d)
                     d = delta;
               }
               err += (int64_t)d * d;
               if (err >= best)
                  break;
            }
            if (err < best) {
               best = err;
               radius = (int)sqrt((double)err) / den + 2;
               out[0] = (base & 255) | (mult << 12) | (t << 8);
               out[1] = 0;
               for (int z = 0; z < count; z++) {
                  int k = order[z], j0 = 0;
                  for (int j = 1; j < 8; j++)
                     if (abs(v[j] - target[k]) < abs(v[j0] - target[k]))
                        j0 = j;
                  out[1] |= j0 << (3 * k);
               }
               if (!err)
                  return;
            }
         }
      }
   }
}

static void
eac_constants(int sign)
{
   for (int i = 0; i < 2048 - sign; i++) {
      int v = i - sign * 1023;
      int base = sign ? clamp_i((v + (v < 0 ? -4 : 4)) / 8, -127, 127) : v / 8;
      uint32_t *out = lut + ETC_WORDS + 2 * (EAC_CONSTANTS + sign * 2048 + i);
      int t = 0, j = 0;
      for (; t < 16; t++) {
         for (j = 0; j < 8; j++)
            if (8 * base + (sign ? 0 : 4) + eac_mod_table[t][j] == v)
               break;
         if (j < 8)
            break;
      }
      if (t == 16)
         abort();
      out[0] = (base & 255) | (t << 8);
      out[1] = j * 0x249249u;
   }
}

/* Each row owns disjoint records, regardless of worker scheduling. */
static unsigned next_row;

static void *
worker(void *unused)
{
   (void)unused;
   for (;;) {
      unsigned row = __atomic_fetch_add(&next_row, 1, __ATOMIC_RELAXED);
      if (row >= 512)
         return NULL;
      int sign = row & 1, a = (row >> 1) - 127 * sign;
      if (a > 255 - 128 * sign)
         continue;
      for (int b = -127 * sign; b <= 255 - 128 * sign; b++) {
         for (int mask = 0; mask < (a > b ? 1 : 4); mask++)
            eac_ramp(a, b, sign, mask);
      }
      if (!sign)
         for (int x = 256 * a; x < 256 * (a + 1); x++)
            constant_block(x);
   }
}

int
main(int argc, char **argv)
{
   if (argc != 2)
      return 1;

   etc_tables();
   eac_constants(0);
   eac_constants(1);
   pthread_t threads[15];
   long cpus = sysconf(_SC_NPROCESSORS_ONLN);
   int n = 0;
   while (n < 15 && n + 1 < cpus && !pthread_create(&threads[n], NULL, worker, NULL))
      n++;
   worker(NULL);
   for (int i = 0; i < n; i++)
      pthread_join(threads[i], NULL);

   FILE *f = fopen(argv[1], "w");
   if (!f)
      return 1;
   fprintf(f, "/* Generated by gen_bcn_etc2_lut.c. SPDX-License-Identifier: MIT */\n"
              "#include <stdint.h>\nconst uint32_t wrapper_bcn_lut[] = {\n");
   for (unsigned i = 0; i < ETC_WORDS + EAC_WORDS; i++)
      fprintf(f, "0x%x,%s", lut[i], (i & 7) == 7 ? "\n" : "");
   fprintf(f, "};\n");
   int failed = ferror(f);
   return fclose(f) || failed;
}
