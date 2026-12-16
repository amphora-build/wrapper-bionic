/*
 * BC1 -> ETC2 and BC4/5 -> EAC. Integer scoring and tie breaks match the
 * compute shaders. Input and output are little-endian pairs of words.
 * Copyright 2026 Amphora Contributors
 * SPDX-License-Identifier: MIT
 */
#include "wrapper_bcn_etc2.h"

#include <limits.h>
#include <string.h>

static int
clamp_i(int v, int lo, int hi)
{
   return v < lo ? lo : v > hi ? hi : v;
}

void
wrapper_bcn_transcode_bc4_to_eac_block(const uint8_t bc[8], uint8_t out[8], bool is_signed)
{
   /* Two 24-bit halves avoid a shift across the 32-bit boundary. */
   uint32_t x, y;
   memcpy(&x, bc, 4);
   memcpy(&y, bc + 4, 4);
   uint32_t halves[] = { (x >> 16) | (y << 16), y >> 8 };
   unsigned mask = 0;
   for (int i = 0; i < 16; i++)
      mask |= 1u << ((halves[i >> 3] >> (3 * (i & 7))) & 7);

   int a = is_signed ? clamp_i((int8_t)bc[0], -127, 127) : bc[0];
   int b = is_signed ? clamp_i((int8_t)bc[1], -127, 127) : bc[1];
   unsigned index = eac_record_index(a, b, is_signed, mask >> 6);
   if (!(mask & (mask - 1))) {
      int k = __builtin_ctz(mask), steps = a > b ? 7 : 5;
      int i = k < 2 ? k * steps : k - 1;
      int den = steps * (is_signed ? 127 : 255), limit = is_signed ? 1023 : 2047;
      int v = ((steps - i) * a + i * b) * limit;
      int target = (v + (v < 0 ? -den / 2 : den / 2)) / den;
      if (steps == 5 && k >= 6)
         target = k == 7 ? limit : (is_signed ? -1023 : 0);
      index = EAC_CONSTANTS + is_signed * 2048 + target + is_signed * 1023;
   }

   const uint32_t *record = wrapper_bcn_lut + ETC_WORDS + 2 * index;
   uint32_t hi = 0, lo = 0;
   for (int i = 0; i < 16; i++) {
      int shift = 3 * ((i >> 2) + 4 * (i & 1));
      unsigned k = (halves[(i >> 1) & 1] >> shift) & 7;
      hi = (hi << 3) | (lo >> 29);
      lo = (lo << 3) | ((record[1] >> (3 * k)) & 7);
   }
   uint32_t words[] = { record[0] | (hi << 24) | ((hi & 0xff00) << 8), __builtin_bswap32(lo) };
   memcpy(out, words, 8);
}

void
wrapper_bcn_transcode_bc5_to_eac_block(const uint8_t bc[16], uint8_t out[16], bool is_signed)
{
   wrapper_bcn_transcode_bc4_to_eac_block(bc, out, is_signed);
   wrapper_bcn_transcode_bc4_to_eac_block(bc + 8, out + 8, is_signed);
}

/* Score the four BC colours in parallel. Selector in the low two bits
 * gives a stable first-selector tie break. */
typedef int int4 __attribute__((vector_size(16)));

static unsigned
score(const int4 rgb[3], const int base[2][3], const uint32_t *mods,
      const int n[4], bool h_mode, bool transparent, unsigned *map)
{
   int4 low = { INT_MAX, INT_MAX, INT_MAX, INT_MAX };
   for (int j = 0; j < 4; j++) {
      if (transparent && j == 2)
         continue;
      const int *q = base[j >= (h_mode ? 2 : 1)];
      int m = (int16_t)(mods[j >> 1] >> (16 * (j & 1)));
      int4 cost = { 0 };
      for (int c = 0; c < 3; c++) {
         int4 d = rgb[c] - clamp_i(q[c] + m, 0, 255);
         cost += d * d;
      }
      cost = cost * 4 + j;
      int4 better = cost < low;
      low = (better & cost) | (~better & low);
   }
   unsigned error = 0, selectors = 0;
   for (int i = 0; i < 4; i++) {
      error += (low[i] >> 2) * n[i];
      selectors |= (low[i] & 3) << (2 * i);
   }
   *map = transparent ? (selectors & 63) | 128 : selectors;
   return error;
}

static void
fit_bases(const int4 rgb[3], const int all[4], const int n[4], bool individual, int base[2][3])
{
   int count[2] = { 0 };
   for (int i = 0; i < 4; i++) {
      for (int s = 0; s < 2; s++) {
         int weight = s ? all[i] - n[i] : n[i];
         count[s] += weight;
         for (int c = 0; c < 3; c++)
            base[s][c] += weight * rgb[c][i];
      }
   }
   int total = count[0] + count[1];
   for (int c = 0; c < 3; c++) {
      for (int s = 0; s < 2; s++) {
         if (count[s])
            base[s][c] = (base[s][c] * (individual ? 15 : 31) + 127 * count[s]) /
                         (255 * count[s]);
      }
      if (!count[0])
         base[0][c] = base[1][c];
      if (!count[1])
         base[1][c] = base[0][c];
      if (!individual) {
         int delta = clamp_i(base[1][c] - base[0][c], -4, 3);
         base[0][c] = (count[0] * base[0][c] + count[1] * (base[1][c] - delta) +
                       total / 2) / total;
         base[1][c] = base[0][c] + delta;
      }
   }
}

static void
try_planar(const int4 rgb[3], uint32_t bits, unsigned best, uint32_t words[2])
{
   unsigned error = 0;
   uint32_t header = 0, pixels = 0;
   for (int c = 0; c < 3; c++) {
      int sum = 0, dx = 0, dy = 0;
      for (int i = 0; i < 16; i++) {
         int v = rgb[c][(bits >> (2 * i)) & 3];
         sum += v;
         dx += v * (2 * (i & 3) - 3);
         dy += v * (2 * (i >> 2) - 3);
      }
      /* Least-squares plane extrapolated to (0,0), (4,0), (0,4). */
      int origin = 5 * sum - 3 * (dx + dy);
      int p[] = { origin, origin + 8 * dx, origin + 8 * dy };
      for (int j = 0; j < 3; j++) {
         int v = clamp_i((p[j] + 40) / 80, 0, 255);
         const uint32_t *entry = wrapper_bcn_lut + ETC_PLANAR + 3 * ((3 * c + j) * 256 + v);
         header |= entry[0];
         pixels |= entry[1];
         p[j] = entry[2];
      }
      for (int i = 0; i < 16; i++) {
         int v = 4 * p[0] + (i & 3) * (p[1] - p[0]) + (i >> 2) * (p[2] - p[0]);
         int d = rgb[c][(bits >> (2 * i)) & 3] - clamp_i((v + 2) / 4, 0, 255);
         error += d * d;
      }
   }
   if (error < best) {
      words[0] = header;
      words[1] = pixels;
   }
}

void
wrapper_bcn_transcode_bc1_to_etc2_block(const uint8_t bc[8], uint8_t out[8], bool punchthrough)
{
   unsigned a = bc[0] | bc[1] << 8, b = bc[2] | bc[3] << 8;
   uint32_t bits;
   memcpy(&bits, bc + 4, 4);
   if (bits == 0 || bits == 0x55555555u) {
      memcpy(out, wrapper_bcn_lut + 2 * (bits ? b : a), 8);
      return;
   }
   bool four = a > b;
   if (punchthrough && !four && bits == UINT32_MAX) {
      memcpy(out, (uint32_t[]){ 0, 0xffff }, 8);
      return;
   }

   int4 rgb[3];
   for (int c = 0; c < 3; c++) {
      int m = c == 1 ? 63 : 31, shift = c == 0 ? 11 : c == 1 ? 5 : 0;
      int u = (a >> shift) & m, v = (b >> shift) & m;
      rgb[c] = (int4) {
         (u * 255 + m / 2) / m, (v * 255 + m / 2) / m,
         four ? ((2 * u + v) * 85 + m / 2) / m : ((u + v) * 255 + m) / (2 * m),
         four ? ((u + 2 * v) * 85 + m / 2) / m : 0,
      };
   }
   uint32_t eq[4];
   int all[4];
   for (int i = 0; i < 4; i++) {
      uint32_t z = bits ^ (i * 0x55555555u);
      eq[i] = ~(z | (z >> 1)) & 0x55555555u;
      all[i] = __builtin_popcount(eq[i]);
   }
   bool transparent = punchthrough && !four && eq[3];
   if (transparent)
      all[3] = eq[3] = 0;

   unsigned best = UINT_MAX, maps = 0, half_mask = 0;
   uint32_t words[2] = { 0 };
   /* T, H, then both orientations of Differential and (RGB only) Individual. */
   for (int mode = 0; mode < (punchthrough ? 4 : 6); mode++) {
      bool global = mode < 2, h_mode = mode == 1, individual = mode >= 4;
      uint32_t mask = mode & 1 ? 0xffffu : 0x0f0f0f0fu;
      int n[4], base[2][3] = { 0 };
      for (int i = 0; i < 4; i++)
         n[i] = global ? all[i] : __builtin_popcount(eq[i] & mask);
      if (!global)
         fit_bases(rgb, all, n, individual, base);

      unsigned total = 0, selectors = 0, header = 0;
      const uint32_t *range = wrapper_bcn_lut + ETC_RANGES + (global ? mode : 2) * 6 +
                              (transparent ? 2 : four ? 0 : 4);
      for (int s = 0; s < (global ? 1 : 2); s++) {
         unsigned error = UINT_MAX, win_map = 0, win_header = 0;
         for (unsigned z = range[0]; z < range[1]; z += 3) {
            const uint32_t *candidate = wrapper_bcn_lut + z;
            unsigned data = candidate[0], word;
            int colors[2][3];
            if (global) {
               unsigned keys[2] = { 0 };
               for (int j = 0; j < 2; j++) {
                  unsigned pair = data >> (4 * j);
                  for (int c = 0; c < 3; c++) {
                     int q = (rgb[c][pair & 3] + rgb[c][(pair >> 2) & 3] + 17) / 34;
                     keys[j] = keys[j] * 16 + q;
                     colors[j][c] = q * 17;
                  }
               }
               if (h_mode && ((keys[0] >= keys[1]) != !!(data & 256)))
                  continue;
               const uint32_t *p = wrapper_bcn_lut + ETC_HEADERS + mode * 8192;
               word = p[keys[0]] | p[4096 + keys[1]] | (data & 0xff000000u);
            } else {
               word = data << (s ? 26 : 29);
               for (int c = 0; c < 3; c++) {
                  int q = base[s][c];
                  unsigned field = individual ? (s ? q : q * 16) :
                                   (s ? (q - base[0][c]) & 7 : q * 8);
                  word |= field << (8 * c);
                  colors[0][c] = colors[1][c] = individual ? q * 17 : (q << 3 | q >> 2);
               }
            }
            unsigned map;
            unsigned e = score(rgb, colors, candidate + 1, n, h_mode, transparent, &map);
            if (e < error) {
               error = e;
               win_map = map;
               win_header = word;
            }
         }
         total += error;
         selectors |= win_map << (8 * s);
         header |= win_header;
         for (int i = 0; i < 4; i++)
            n[i] = all[i] - n[i];
      }
      if (total < best) {
         best = total;
         unsigned flags = (!transparent && !individual ? 2 : 0) | (global ? 0 : mode & 1);
         words[0] = header | flags << 24;
         maps = selectors;
         half_mask = global ? UINT_MAX : mask;
      }
   }

   /* Transpose the winning selectors into the two big-endian bitplanes. */
   for (unsigned i = 0; i < 16; i++) {
      unsigned k = (bits >> (2 * i)) & 3;
      unsigned shift = 2 * k + ((half_mask >> (2 * i)) & 1 ? 0 : 8);
      unsigned s = (maps >> shift) & 3;
      words[1] |= ((s >> 1) | ((s & 1) << 16)) << (((i >> 2) + 4 * (i & 3)) ^ 8);
   }
   if (!transparent)
      try_planar(rgb, bits, best, words);
   memcpy(out, words, 8);
}

void
wrapper_bcn_transcode_etc2_rows(const uint8_t *src, uint8_t *dst,
                               int block_x, int block_x_src, int by0, int by1, VkFormat format)
{
   bool bc5 = format == VK_FORMAT_BC5_UNORM_BLOCK || format == VK_FORMAT_BC5_SNORM_BLOCK;
   bool bc4 = format == VK_FORMAT_BC4_UNORM_BLOCK || format == VK_FORMAT_BC4_SNORM_BLOCK;
   bool snorm = format == VK_FORMAT_BC4_SNORM_BLOCK || format == VK_FORMAT_BC5_SNORM_BLOCK;
   bool rgba = format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || format == VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
   int bytes = bc5 ? 16 : 8;
   for (int y = by0; y < by1; y++) {
      const uint8_t *s = src + (size_t)y * block_x_src * bytes;
      uint8_t *d = dst + (size_t)y * block_x * bytes;
      for (int x = 0; x < block_x; x++, s += bytes, d += bytes) {
         if (bc5)
            wrapper_bcn_transcode_bc5_to_eac_block(s, d, snorm);
         else if (bc4)
            wrapper_bcn_transcode_bc4_to_eac_block(s, d, snorm);
         else
            wrapper_bcn_transcode_bc1_to_etc2_block(s, d, rgba);
      }
   }
}
