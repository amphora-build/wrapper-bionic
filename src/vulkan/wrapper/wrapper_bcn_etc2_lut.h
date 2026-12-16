/* SPDX-License-Identifier: MIT */
#ifndef WRAPPER_BCN_ETC2_LUT_H
#define WRAPPER_BCN_ETC2_LUT_H

#include <stdint.h>

/* Word offsets in the shared CPU/GPU table. Keep in sync with the shaders. */
enum {
   ETC_RANGES = 2 * 65536,            /* RGB565 -> opaque constant block */
   ETC_HEADERS = ETC_RANGES + 18,     /* 3 modes x 3 palettes x [begin,end) */
   ETC_CANDIDATES = ETC_HEADERS + 4 * 4096,
   ETC_PLANAR = ETC_CANDIDATES + 3 * 256,
   ETC_WORDS = ETC_PLANAR + 3 * 9 * 256,

   EAC_RAMP8 = 256 * 255 / 2,
   EAC_PER_SIGN = EAC_RAMP8 + 4 * (256 * 257 / 2),
   EAC_CONSTANTS = 2 * EAC_PER_SIGN,
   EAC_WORDS = 2 * (EAC_CONSTANTS + 2 * 2048),
};

extern const uint32_t wrapper_bcn_lut[ETC_WORDS + EAC_WORDS];

static inline unsigned
eac_record_index(int a, int b, int sign, unsigned extremes)
{
   a += sign * 127;
   b += sign * 127;
   unsigned offset = sign * EAC_PER_SIGN;
   if (a > b)
      return offset + a * (a - 1) / 2 + b;
   return offset + EAC_RAMP8 + 4 * (b * (b + 1) / 2 + a) + extremes;
}

#endif
