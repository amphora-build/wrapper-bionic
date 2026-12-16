#include "wrapper_bcdec.h"
#include "wrapper_bcn_etc2.h"
#include "wrapper_bcn_gpu.h"
#include "wrapper_log.h"
#include "wrapper_util.h"

#define XXH_STATIC_LINKING_ONLY
#define XXH_IMPLEMENTATION
#include "util/xxhash.h"

#include <math.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <dlfcn.h>

#define BCDEC_BC4BC5_PRECISE
#define BCDEC_IMPLEMENTATION

#include "bcdec.h"
#include "wrapper_astcenc.h"

/* Emulated BC formats are stored as ASTC no larger than the BC data, as a
 * driver with native BC would hold them. WRAPPER_BCN_ASTC=0 decodes them
 * exactly to RGBA instead. */
static int
astc_enabled(void)
{
   static int e = -1;
   if (e == -1)
      e = getenv("WRAPPER_BCN_ASTC") ? atoi(getenv("WRAPPER_BCN_ASTC")) : 1;
   return e;
}

/* ASTC block footprint: 0 = 4x4 (8bpp, crisp), 1 = 8x8 (2bpp, 4x smaller/softer).
 * Selected by WRAPPER_ASTC_BLOCK ("4x4" default, "8x8"). */
/* bcnEmulationType=compute (ENABLE_BCN_COMPUTE=1, the app's default) means
 * the parity policy whatever the quality setting; 8x8 is taken only with
 * bcnEmulationType=cpu and quality=low. The app leaves compute off on
 * Samsung's Xclipse driver, so a Samsung GPU gets the parity policy too
 * unless WRAPPER_BCN_KEEP_8X8=1. */
static uint32_t bcn_vendor;

void
bcn_set_vendor(uint32_t vendor)
{
   __atomic_store_n(&bcn_vendor, vendor, __ATOMIC_RELAXED);
}

static int
astc_block8(void)
{
   static int b = -1;
   if (b == -1) {
      const char *e = getenv("WRAPPER_ASTC_BLOCK");
      const char *compute = getenv("ENABLE_BCN_COMPUTE");
      const char *keep = getenv("WRAPPER_KEEP_BCN_LAYER");
      const char *keep8 = getenv("WRAPPER_BCN_KEEP_8X8");
      int v = (e && strstr(e, "8x8")) ? 1 : 0;
      if (compute && atoi(compute) && !(keep && atoi(keep)))
         v = 0;
      if (v && !(compute && atoi(compute)) && !(keep8 && atoi(keep8)) &&
          __atomic_load_n(&bcn_vendor, __ATOMIC_RELAXED) == 0x144d) {
         v = 0;
         wrapper_diag_append("[BCN] Samsung GPU without bcnEmulationType=compute (the app "
                             "excludes Xclipse): parity storage instead of 8x8 "
                             "(WRAPPER_BCN_KEEP_8X8=1 keeps 8x8)\n");
      }
      b = v;
   }
   return b;
}

/* WRAPPER_BCN_POLICY=bc1=6x6,bc2=4x4,...,maxdim=1024
 * Per-format ASTC block (4x4, 6x6, 8x8) and a base-level cap. A key left out
 * keeps the stock behaviour (bcn_astc_edge, no cap). bc6h takes 4x4 only. */
enum {
   BCN_POL_BC1, BCN_POL_BC2, BCN_POL_BC3, BCN_POL_BC4, BCN_POL_BC5,
   BCN_POL_BC7, BCN_POL_BC6H, BCN_POL_COUNT
};

static const char *const bcn_pol_keys[BCN_POL_COUNT] = {
   "bc1", "bc2", "bc3", "bc4", "bc5", "bc7", "bc6h"
};

static struct {
   int block[BCN_POL_COUNT]; /* 0 = stock, else 4/6/8 */
   uint32_t maxdim;          /* 0 = no cap */
   char desc[160];
} bcn_pol;

static pthread_once_t bcn_pol_once = PTHREAD_ONCE_INIT;
static int bcn_astc_hdr;

static void
bcn_policy_parse(void)
{
   const char *e = getenv("WRAPPER_BCN_POLICY");
   if (!e) {
      snprintf(bcn_pol.desc, sizeof(bcn_pol.desc), "unset");
      return;
   }
   char *copy = strdup(e), *save = NULL;
   for (char *it = copy ? strtok_r(copy, ",", &save) : NULL; it;
        it = strtok_r(NULL, ",", &save)) {
      while (*it == ' ')
         it++;
      char *eq = strchr(it, '=');
      if (!eq) {
         WRAPPER_LOG(info, "BCn policy: ignoring '%s'", it);
         continue;
      }
      *eq = 0;
      char *val = eq + 1;
      while (*val == ' ')
         val++;
      for (char *t = val + strlen(val); t > val && t[-1] == ' '; t--)
         t[-1] = 0;
      for (char *t = eq; t > it && t[-1] == ' '; t--)
         t[-1] = 0;
      if (!strcmp(it, "maxdim")) {
         char *end = NULL;
         unsigned long v = strtoul(val, &end, 10);
         if (end == val || *end || v > 65536)
            WRAPPER_LOG(info, "BCn policy: ignoring maxdim=%s", val);
         else
            bcn_pol.maxdim = (uint32_t)v;
         continue;
      }
      int idx = -1;
      for (int i = 0; i < BCN_POL_COUNT; i++)
         if (!strcmp(it, bcn_pol_keys[i]))
            idx = i;
      int b = !strcmp(val, "4x4") ? 4 : !strcmp(val, "6x6") ? 6 :
              !strcmp(val, "8x8") ? 8 : 0;
      if (idx < 0 || !b) {
         WRAPPER_LOG(info, "BCn policy: ignoring %s=%s", it, val);
         continue;
      }
      if (idx == BCN_POL_BC6H && b != 4) {
         WRAPPER_LOG(info, "BCn policy: no %dx%d encoder for %s, stock", b, b, it);
         continue;
      }
      bcn_pol.block[idx] = b;
   }
   free(copy);
   int n = 0;
   for (int i = 0; i < BCN_POL_COUNT; i++) {
      int b = bcn_pol.block[i];
      n += snprintf(bcn_pol.desc + n, sizeof(bcn_pol.desc) - n,
                    b ? "%s=%dx%d " : "%s=stock ", bcn_pol_keys[i], b, b);
   }
   snprintf(bcn_pol.desc + n, sizeof(bcn_pol.desc) - n, "maxdim=%u", bcn_pol.maxdim);
   WRAPPER_LOG(info, "BCn policy: %s", bcn_pol.desc);
}

const char *
bcn_policy_desc(void)
{
   pthread_once(&bcn_pol_once, bcn_policy_parse);
   return bcn_pol.desc;
}

static int
bcn_policy_block(int idx)
{
   pthread_once(&bcn_pol_once, bcn_policy_parse);
   return bcn_pol.block[idx];
}

int
bcn_policy_bc6h_hdr(void)
{
   return astc_enabled() != 0;
}

/* Set per device: BC6H goes to ASTC 4x4 HDR only when the device enabled it. */
void
bcn_set_astc_hdr(int on)
{
   __atomic_store_n(&bcn_astc_hdr, on, __ATOMIC_RELAXED);
}

int
bcn_policy_etc2(void)
{
   static int e = -1;
   if (e == -1) {
      const char *env = getenv("WRAPPER_BCN_ETC2");
      e = env ? (atoi(env) != 0) : 1;
   }
   return astc_enabled() && e;
}

int
is_etc2_eac(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
   case VK_FORMAT_EAC_R11_UNORM_BLOCK:
   case VK_FORMAT_EAC_R11_SNORM_BLOCK:
   case VK_FORMAT_EAC_R11G11_UNORM_BLOCK:
   case VK_FORMAT_EAC_R11G11_SNORM_BLOCK:
      return 1;
   default:
      return 0;
   }
}

int
bcn_etc2_block_bytes(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
   case VK_FORMAT_EAC_R11_UNORM_BLOCK:
   case VK_FORMAT_EAC_R11_SNORM_BLOCK:
      return 8;
   case VK_FORMAT_EAC_R11G11_UNORM_BLOCK:
   case VK_FORMAT_EAC_R11G11_SNORM_BLOCK:
      return 16;
   default:
      return 0;
   }
}

/* ASTC block edge for a BCn format: the policy entry, else the largest block
 * that is not bigger than the BC block in bits per texel. BC1 and BC4 hold
 * 4 bits per texel, so they take 6x6 (3.56); the 8-bit formats take 4x4.
 * WRAPPER_ASTC_BLOCK=8x8 (quality=low) takes 8x8, except for BC5. */
static int
bcn_astc_edge(int idx)
{
   int b = bcn_policy_block(idx);
   if (b)
      return b;
   if (astc_block8())
      return idx == BCN_POL_BC5 ? 4 : 8;
   return idx == BCN_POL_BC1 || idx == BCN_POL_BC4 ? 6 : 4;
}

int
is_astc_4x4(VkFormat format)
{
   return format == VK_FORMAT_ASTC_4x4_UNORM_BLOCK ||
          format == VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
}

int
is_astc_6x6(VkFormat format)
{
   return format == VK_FORMAT_ASTC_6x6_UNORM_BLOCK ||
          format == VK_FORMAT_ASTC_6x6_SRGB_BLOCK;
}

int
is_astc_8x8(VkFormat format)
{
   return format == VK_FORMAT_ASTC_8x8_UNORM_BLOCK ||
          format == VK_FORMAT_ASTC_8x8_SRGB_BLOCK;
}

int
is_astc(VkFormat format)
{
   return is_astc_4x4(format) || is_astc_6x6(format) || is_astc_8x8(format);
}

int
is_astc_hdr_4x4(VkFormat format)
{
   return format == VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK;
}

/* L1-resident 4-row strip buffer and persistent 3-worker pthread pool for CPU
 * BCn decoding. Small textures (< 1024 blocks or < 4 block-rows) decode on the
 * calling thread with zero synchronization; larger textures split block-rows
 * across 3 persistent workers + calling thread (up to 4 threads total). */
#define BCN_STRIP_ROW_BYTES      4096
#define BCN_STRIP_BUF_BYTES      (4 * BCN_STRIP_ROW_BYTES)
#define BCN_POOL_WORKERS         3
#define BCN_PARALLEL_MIN_BLOCKS  1024
#define BCN_PARALLEL_MIN_BLOCK_Y 4

struct bcn_decode_job {
   const char *src;
   uint8_t *dst;
   int w;
   int h;
   int block_x;
   int block_x_src;
   int block_y;
   int dst_stride;
   int texel_size;
   VkFormat format;
   int for_astc;
   int for_etc2;
};

static int
get_block_size(VkFormat format) 
{
    switch(format) {
       case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
       case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
       case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
       case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
       case VK_FORMAT_BC4_UNORM_BLOCK:
       case VK_FORMAT_BC4_SNORM_BLOCK:
          return 8;
       default:
          return 16;
    }
}

/* An RGB half texel as B10G11R11 (5-bit exponents, 6/6/5-bit mantissas,
 * rounded to nearest). Negative values and NaN become 0. */
static uint32_t
bcn_half_to_b10g11r11(const uint16_t rgb[3])
{
   static const int mbits[3] = { 6, 6, 5 };
   uint32_t out = 0, shift = 0;
   for (int c = 0; c < 3; c++) {
      uint32_t h = rgb[c];
      uint32_t drop = 10 - mbits[c];
      uint32_t maxv = (30u << mbits[c]) | ((1u << mbits[c]) - 1);
      uint32_t v;
      if ((h & 0x8000) || (h & 0x7fff) > 0x7c00)
         v = 0;
      else
         v = MIN2(((h & 0x7fff) + (1u << (drop - 1))) >> drop, maxv);
      out |= v << shift;
      shift += mbits[c] + 5;
   }
   return out;
}

static const char *
bcn_format_name(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return "bc1";
   case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: return "bc2";
   case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: return "bc3";
   case VK_FORMAT_BC4_UNORM_BLOCK: case VK_FORMAT_BC4_SNORM_BLOCK: return "bc4";
   case VK_FORMAT_BC5_UNORM_BLOCK: case VK_FORMAT_BC5_SNORM_BLOCK: return "bc5";
   case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK: return "bc6h";
   default: return "bc7";
   }
}

/* BC4/BC5 into an RGBA scratch with the layout D3D and GL sample them with:
 * BC4 as (r, 0, 0, 1), BC5 as (r, g, 0, 1). */
static void
bcn_decode_rg_rgba(VkFormat format, const char *src, unsigned char *dst, int stride)
{
   unsigned char tmp[32];

   if (format == VK_FORMAT_BC5_UNORM_BLOCK) {
      bcdec_bc5(src, tmp, 8, 0);
      for (int y = 0; y < 4; y++) {
         for (int x = 0; x < 4; x++) {
            unsigned char *p = dst + y * stride + x * 4;
            p[0] = tmp[y * 8 + x * 2];
            p[1] = tmp[y * 8 + x * 2 + 1];
            p[2] = 0;
            p[3] = 255;
         }
      }
   } else {
      bcdec_bc4(src, tmp, 4, 0);
      for (int y = 0; y < 4; y++) {
         for (int x = 0; x < 4; x++) {
            unsigned char *p = dst + y * stride + x * 4;
            p[0] = tmp[y * 4 + x];
            p[1] = p[2] = 0;
            p[3] = 255;
         }
      }
   }
}

static void
bcn_decode_rows(const struct bcn_decode_job *job, int by_start, int by_end)
{
   if (job->for_etc2) {
      wrapper_bcn_transcode_etc2_rows((const uint8_t *)job->src, job->dst,
                                      job->block_x, job->block_x_src,
                                      by_start, by_end, job->format);
      return;
   }

   __attribute__((aligned(64))) uint8_t strip_buf[BCN_STRIP_BUF_BYTES];

   const char *src = job->src;
   uint8_t *dst = job->dst;
   const int w = job->w;
   const int h = job->h;
   const int block_x = job->block_x;
   const int block_x_src = job->block_x_src;
   const int dst_stride = job->dst_stride;
   const int texel_size = job->texel_size;
   const VkFormat format = job->format;
   const int for_astc = job->for_astc;
   const int block_size = get_block_size(format);
   const int is_signed = format == VK_FORMAT_BC4_SNORM_BLOCK ||
                         format == VK_FORMAT_BC5_SNORM_BLOCK ||
                         format == VK_FORMAT_BC6H_SFLOAT_BLOCK;
   const int chunk_blocks = BCN_STRIP_ROW_BYTES / (4 * texel_size);

   for (int by = by_start; by < by_end; by++) {
      const int pixel_y0 = by * 4;
      const int rows = MIN2(4, h - pixel_y0);

      for (int bx0 = 0; bx0 < block_x; bx0 += chunk_blocks) {
         const int nblocks = MIN2(chunk_blocks, block_x - bx0);
         const int strip_pitch = nblocks * 4 * texel_size;
         const char *src_row = src + ((size_t)by * block_x_src + bx0) * block_size;

         switch (format) {
         case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
         case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
            for (int k = 0; k < nblocks; k++) {
               uint8_t *blk_dst = strip_buf + (size_t)k * 16;
               bcdec_bc1(src_row + (size_t)k * block_size, blk_dst, strip_pitch);
               for (int y = 0; y < 4; y++) {
                  uint8_t *row = blk_dst + (size_t)y * strip_pitch;
                  row[3] = 255;
                  row[7] = 255;
                  row[11] = 255;
                  row[15] = 255;
               }
            }
            break;
         case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
         case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
            for (int k = 0; k < nblocks; k++) {
               bcdec_bc1(src_row + (size_t)k * block_size,
                         strip_buf + (size_t)k * 16, strip_pitch);
            }
            break;
         case VK_FORMAT_BC2_SRGB_BLOCK:
         case VK_FORMAT_BC2_UNORM_BLOCK:
            for (int k = 0; k < nblocks; k++) {
               bcdec_bc2(src_row + (size_t)k * block_size,
                         strip_buf + (size_t)k * 16, strip_pitch);
            }
            break;
         case VK_FORMAT_BC3_UNORM_BLOCK:
         case VK_FORMAT_BC3_SRGB_BLOCK:
            for (int k = 0; k < nblocks; k++) {
               bcdec_bc3(src_row + (size_t)k * block_size,
                         strip_buf + (size_t)k * 16, strip_pitch);
            }
            break;
         case VK_FORMAT_BC4_UNORM_BLOCK:
            if (for_astc) {
               for (int k = 0; k < nblocks; k++) {
                  bcn_decode_rg_rgba(format, src_row + (size_t)k * block_size,
                                     strip_buf + (size_t)k * 16, strip_pitch);
               }
            } else {
               for (int k = 0; k < nblocks; k++) {
                  bcdec_bc4(src_row + (size_t)k * block_size,
                            strip_buf + (size_t)k * 4, strip_pitch, 0);
               }
            }
            break;
         case VK_FORMAT_BC4_SNORM_BLOCK:
            if (for_astc) {
               memset(strip_buf, 0, (size_t)4 * strip_pitch);
            } else {
               for (int k = 0; k < nblocks; k++) {
                  bcdec_bc4(src_row + (size_t)k * block_size,
                            strip_buf + (size_t)k * 4, strip_pitch, 1);
               }
            }
            break;
         case VK_FORMAT_BC5_UNORM_BLOCK:
            if (for_astc) {
               for (int k = 0; k < nblocks; k++) {
                  bcn_decode_rg_rgba(format, src_row + (size_t)k * block_size,
                                     strip_buf + (size_t)k * 16, strip_pitch);
               }
            } else {
               for (int k = 0; k < nblocks; k++) {
                  bcdec_bc5(src_row + (size_t)k * block_size,
                            strip_buf + (size_t)k * 8, strip_pitch, 0);
               }
            }
            break;
         case VK_FORMAT_BC5_SNORM_BLOCK:
            if (for_astc) {
               memset(strip_buf, 0, (size_t)4 * strip_pitch);
            } else {
               for (int k = 0; k < nblocks; k++) {
                  bcdec_bc5(src_row + (size_t)k * block_size,
                            strip_buf + (size_t)k * 8, strip_pitch, 1);
               }
            }
            break;
         case VK_FORMAT_BC6H_SFLOAT_BLOCK:
         case VK_FORMAT_BC6H_UFLOAT_BLOCK:
            for (int k = 0; k < nblocks; k++) {
               uint16_t rgb[48];
               uint8_t *blk_dst = strip_buf + (size_t)k * 4 * texel_size;
               bcdec_bc6h_half(src_row + (size_t)k * block_size, rgb, 12, is_signed);
               if (!for_astc && texel_size == 4) {
                  for (int y = 0; y < 4; y++) {
                     uint32_t *row = (uint32_t *)(blk_dst + (size_t)y * strip_pitch);
                     const uint16_t *rgb_row = rgb + y * 12;
                     for (int x = 0; x < 4; x++)
                        row[x] = bcn_half_to_b10g11r11(rgb_row + x * 3);
                  }
               } else if (for_astc) {
                  for (int y = 0; y < 4; y++) {
                     uint16_t *row = (uint16_t *)(blk_dst + (size_t)y * strip_pitch);
                     const uint16_t *rgb_row = rgb + y * 12;
                     for (int x = 0; x < 4; x++) {
                        uint16_t r = rgb_row[x * 3 + 0];
                        uint16_t g = rgb_row[x * 3 + 1];
                        uint16_t b = rgb_row[x * 3 + 2];
                        row[x * 4 + 0] = (r & 0x8000) ? 0 : r;
                        row[x * 4 + 1] = (g & 0x8000) ? 0 : g;
                        row[x * 4 + 2] = (b & 0x8000) ? 0 : b;
                        row[x * 4 + 3] = 0x3c00;
                     }
                  }
               } else {
                  for (int y = 0; y < 4; y++) {
                     uint16_t *row = (uint16_t *)(blk_dst + (size_t)y * strip_pitch);
                     const uint16_t *rgb_row = rgb + y * 12;
                     for (int x = 0; x < 4; x++) {
                        row[x * 4 + 0] = rgb_row[x * 3 + 0];
                        row[x * 4 + 1] = rgb_row[x * 3 + 1];
                        row[x * 4 + 2] = rgb_row[x * 3 + 2];
                        row[x * 4 + 3] = 0x3c00;
                     }
                  }
               }
            }
            break;
         case VK_FORMAT_BC7_SRGB_BLOCK:
         case VK_FORMAT_BC7_UNORM_BLOCK:
            for (int k = 0; k < nblocks; k++) {
               bcdec_bc7(src_row + (size_t)k * block_size,
                         strip_buf + (size_t)k * 16, strip_pitch);
            }
            break;
         default:
            if (for_astc) {
               for (int k = 0; k < nblocks; k++) {
                  bcdec_bc7(src_row + (size_t)k * block_size,
                            strip_buf + (size_t)k * 16, strip_pitch);
               }
            } else {
               memset(strip_buf, 0, (size_t)4 * strip_pitch);
            }
            break;
         }

         const int pixel_x0 = bx0 * 4;
         const int chunk_pixels = MIN2(nblocks * 4, w - pixel_x0);
         const size_t copy_bytes = (size_t)chunk_pixels * texel_size;
         uint8_t *dst_base = dst + (size_t)pixel_y0 * dst_stride +
                             (size_t)pixel_x0 * texel_size;
         for (int y = 0; y < rows; y++) {
            memcpy(dst_base + (size_t)y * dst_stride,
                   strip_buf + (size_t)y * strip_pitch, copy_bytes);
         }
      }
   }
}

static struct {
   pthread_mutex_t lock;
   pthread_cond_t work_cond;
   pthread_cond_t done_cond;
   int worker_count;
   int busy;
   uint64_t generation;
   int pending;
   const struct bcn_decode_job *job;
   int row_start[BCN_POOL_WORKERS];
   int row_end[BCN_POOL_WORKERS];
} bcn_pool;

static pthread_once_t bcn_pool_once = PTHREAD_ONCE_INIT;
static pthread_once_t bcn_thread_opt_once = PTHREAD_ONCE_INIT;
static int bcn_no_thread_opt;

static void
bcn_thread_opt_init(void)
{
   const char *e = getenv("WRAPPER_NO_BCN_THREAD");
   bcn_no_thread_opt = (e && atoi(e) != 0) ? 1 : 0;
}

static int
bcn_threading_disabled(void)
{
   pthread_once(&bcn_thread_opt_once, bcn_thread_opt_init);
   return bcn_no_thread_opt;
}

static void *
bcn_pool_worker(void *arg)
{
   const int id = (int)(uintptr_t)arg;
   uint64_t seen_gen = 0;

   pthread_mutex_lock(&bcn_pool.lock);
   for (;;) {
      while (bcn_pool.generation == seen_gen)
         pthread_cond_wait(&bcn_pool.work_cond, &bcn_pool.lock);

      seen_gen = bcn_pool.generation;
      const struct bcn_decode_job *job = bcn_pool.job;
      int y0 = bcn_pool.row_start[id];
      int y1 = bcn_pool.row_end[id];
      pthread_mutex_unlock(&bcn_pool.lock);

      if (y0 < y1)
         bcn_decode_rows(job, y0, y1);

      pthread_mutex_lock(&bcn_pool.lock);
      if (--bcn_pool.pending == 0)
         pthread_cond_signal(&bcn_pool.done_cond);
   }
   return NULL;
}

static void
bcn_pool_init(void)
{
   pthread_mutex_init(&bcn_pool.lock, NULL);
   pthread_cond_init(&bcn_pool.work_cond, NULL);
   pthread_cond_init(&bcn_pool.done_cond, NULL);

   pthread_attr_t attr;
   bool has_attr = pthread_attr_init(&attr) == 0;
   if (has_attr)
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

   int created = 0;
   for (int i = 0; i < BCN_POOL_WORKERS; i++) {
      pthread_t tid;
      if (pthread_create(&tid, has_attr ? &attr : NULL, bcn_pool_worker,
                         (void *)(uintptr_t)i) != 0)
         break;
      if (!has_attr)
         pthread_detach(tid);
      created++;
   }
   if (has_attr)
      pthread_attr_destroy(&attr);

   bcn_pool.worker_count = created;
}

static void
bcn_decode_dispatch(const struct bcn_decode_job *job)
{
   if (job->w <= 0 || job->h <= 0 || job->block_x <= 0 || job->block_y <= 0)
      return;

   int64_t total_blocks = (int64_t)job->block_x * job->block_y;
   if (total_blocks < BCN_PARALLEL_MIN_BLOCKS ||
       job->block_y < BCN_PARALLEL_MIN_BLOCK_Y ||
       bcn_threading_disabled()) {
      bcn_decode_rows(job, 0, job->block_y);
      return;
   }

   pthread_once(&bcn_pool_once, bcn_pool_init);

   pthread_mutex_lock(&bcn_pool.lock);
   const int nworkers = bcn_pool.worker_count;
   if (nworkers <= 0 || bcn_pool.busy) {
      pthread_mutex_unlock(&bcn_pool.lock);
      bcn_decode_rows(job, 0, job->block_y);
      return;
   }

   bcn_pool.busy = 1;
   const int total_threads = nworkers + 1;
   const int base = job->block_y / total_threads;
   const int rem = job->block_y % total_threads;
   int cur = 0;
   for (int i = 0; i < nworkers; i++) {
      int rows = base + (i < rem ? 1 : 0);
      bcn_pool.row_start[i] = cur;
      bcn_pool.row_end[i] = cur + rows;
      cur += rows;
   }
   const int caller_y0 = cur;
   const int caller_y1 = job->block_y;

   bcn_pool.job = job;
   bcn_pool.pending = nworkers;
   bcn_pool.generation++;
   pthread_cond_broadcast(&bcn_pool.work_cond);
   pthread_mutex_unlock(&bcn_pool.lock);

   if (caller_y0 < caller_y1)
      bcn_decode_rows(job, caller_y0, caller_y1);

   pthread_mutex_lock(&bcn_pool.lock);
   while (bcn_pool.pending > 0)
      pthread_cond_wait(&bcn_pool.done_cond, &bcn_pool.lock);
   bcn_pool.job = NULL;
   bcn_pool.busy = 0;
   pthread_mutex_unlock(&bcn_pool.lock);
}

VkFormat 
get_decode_format_for_bcn(VkFormat bcn_format)
{
   switch(bcn_format) {
      case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
      case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
      case VK_FORMAT_BC2_SRGB_BLOCK:
      case VK_FORMAT_BC3_SRGB_BLOCK:
      case VK_FORMAT_BC7_SRGB_BLOCK:
         return VK_FORMAT_R8G8B8A8_SRGB;
      case VK_FORMAT_BC4_UNORM_BLOCK:
         return VK_FORMAT_R8_UNORM;
      case VK_FORMAT_BC4_SNORM_BLOCK:
         return VK_FORMAT_R8_SNORM;
      case VK_FORMAT_BC5_UNORM_BLOCK:
          return VK_FORMAT_R8G8_UNORM;
      case VK_FORMAT_BC5_SNORM_BLOCK:
         return VK_FORMAT_R8G8_SNORM;
      case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      case VK_FORMAT_BC6H_UFLOAT_BLOCK:
         return VK_FORMAT_R16G16B16A16_SFLOAT;
      default:
         return VK_FORMAT_R8G8B8A8_UNORM;
   }
}

/* Storage (image) format. The UNORM formats go to ASTC (BC4 as luminance,
 * BC5 as luminance + alpha, put back in place by the image view swizzle),
 * BC6H to ASTC 4x4 HDR where the device has it, else unsigned BC6H to
 * B10G11R11 and signed BC6H to RGBA16F. ASTC has no signed formats, so the
 * SNORM BC4/BC5 variants are decoded. */
static int bcn_astc4_decoded;

void
wrapper_bcn_store_4x4_decoded(void)
{
   __atomic_store_n(&bcn_astc4_decoded, 1, __ATOMIC_RELEASE);
}

VkFormat
get_format_for_bcn(struct wrapper_physical_device *pdev, VkFormat bcn_format)
{
   if (astc_enabled()) {
      if (pdev->etc2_ok) {
         switch (bcn_format) {
         case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
            if (!bcn_policy_block(BCN_POL_BC1) && !astc_block8())
               return VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
            break;
         case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
            if (!bcn_policy_block(BCN_POL_BC1) && !astc_block8())
               return VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK;
            break;
         case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
            if (!bcn_policy_block(BCN_POL_BC1) && !astc_block8())
               return VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK;
            break;
         case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
            if (!bcn_policy_block(BCN_POL_BC1) && !astc_block8())
               return VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK;
            break;
         case VK_FORMAT_BC4_UNORM_BLOCK:
         case VK_FORMAT_BC4_SNORM_BLOCK:
            if (!bcn_policy_block(BCN_POL_BC4) && !astc_block8())
               return bcn_format == VK_FORMAT_BC4_SNORM_BLOCK ?
                  VK_FORMAT_EAC_R11_SNORM_BLOCK : VK_FORMAT_EAC_R11_UNORM_BLOCK;
            break;
         case VK_FORMAT_BC5_UNORM_BLOCK:
         case VK_FORMAT_BC5_SNORM_BLOCK:
            if (!bcn_policy_block(BCN_POL_BC5))
               return bcn_format == VK_FORMAT_BC5_SNORM_BLOCK ?
                  VK_FORMAT_EAC_R11G11_SNORM_BLOCK : VK_FORMAT_EAC_R11G11_UNORM_BLOCK;
            break;
         default:
            break;
         }
      }
      int idx = -1;
      switch (bcn_format) {
      case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
      case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
      case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
      case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
         idx = BCN_POL_BC1; break;
      case VK_FORMAT_BC2_SRGB_BLOCK:
      case VK_FORMAT_BC2_UNORM_BLOCK:
         idx = BCN_POL_BC2; break;
      case VK_FORMAT_BC3_SRGB_BLOCK:
      case VK_FORMAT_BC3_UNORM_BLOCK:
         idx = BCN_POL_BC3; break;
      case VK_FORMAT_BC7_SRGB_BLOCK:
      case VK_FORMAT_BC7_UNORM_BLOCK:
         idx = BCN_POL_BC7; break;
      case VK_FORMAT_BC4_UNORM_BLOCK:
         idx = BCN_POL_BC4; break;
      case VK_FORMAT_BC5_UNORM_BLOCK:
         idx = BCN_POL_BC5; break;
      case VK_FORMAT_BC6H_UFLOAT_BLOCK:
      case VK_FORMAT_BC6H_SFLOAT_BLOCK:
         if (__atomic_load_n(&bcn_astc_hdr, __ATOMIC_RELAXED))
            return VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK;
         if (bcn_format == VK_FORMAT_BC6H_UFLOAT_BLOCK)
            return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
         break;
      default:
         break;
      }
      if (idx >= 0) {
         int srgb = get_decode_format_for_bcn(bcn_format) == VK_FORMAT_R8G8B8A8_SRGB;
         int b = bcn_astc_edge(idx);
         if (b == 4 && __atomic_load_n(&bcn_astc4_decoded, __ATOMIC_ACQUIRE))
            return get_decode_format_for_bcn(bcn_format);
         if (b == 6)
            return srgb ? VK_FORMAT_ASTC_6x6_SRGB_BLOCK : VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
         if (b == 8)
            return srgb ? VK_FORMAT_ASTC_8x8_SRGB_BLOCK : VK_FORMAT_ASTC_8x8_UNORM_BLOCK;
         return srgb ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
      }
   }
   return get_decode_format_for_bcn(bcn_format);
}

/* ASTC has no signed counterpart. A mutable BC4/5 image must also
 * accommodate its other signedness, even without an explicit view list. */
VkFormat
bcn_image_format(struct wrapper_physical_device *pdev, VkFormat format, VkImageCreateFlags flags)
{
   VkFormat stored = get_format_for_bcn(pdev, format);
   if ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && is_astc(stored) &&
       (format == VK_FORMAT_BC4_UNORM_BLOCK || format == VK_FORMAT_BC5_UNORM_BLOCK))
      return get_decode_format_for_bcn(format);
   return stored;
}

static double
bcn_stored_bits_per_texel(VkFormat img)
{
   if (is_etc2_eac(img))
      return bcn_etc2_block_bytes(img) / 2.0;
   if (is_astc_6x6(img))
      return 128.0 / 36.0;
   if (is_astc_8x8(img))
      return 2.0;
   if (is_astc_4x4(img) || is_astc_hdr_4x4(img))
      return 8.0;
   return get_texel_size_for_format(img) * 8.0;
}

static const char *
bcn_stored_name(VkFormat img)
{
   switch (img) {
   case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK: return "etc2";
   case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK: return "etc2a1";
   case VK_FORMAT_EAC_R11_UNORM_BLOCK: return "eac_r11";
   case VK_FORMAT_EAC_R11_SNORM_BLOCK: return "eac_r11s";
   case VK_FORMAT_EAC_R11G11_UNORM_BLOCK: return "eac_rg11";
   case VK_FORMAT_EAC_R11G11_SNORM_BLOCK: return "eac_rg11s";
   default: break;
   }
   if (is_astc_6x6(img)) return "astc6x6";
   if (is_astc_8x8(img)) return "astc8x8";
   if (is_astc_hdr_4x4(img)) return "astc4x4hdr";
   if (is_astc_4x4(img)) return "astc4x4";
   switch (img) {
   case VK_FORMAT_R8_UNORM: return "r8";
   case VK_FORMAT_R8_SNORM: return "r8snorm";
   case VK_FORMAT_R8G8_UNORM: return "rg8";
   case VK_FORMAT_R8G8_SNORM: return "rg8snorm";
   case VK_FORMAT_R16G16B16A16_SFLOAT: return "rgba16f";
   case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "b10g11r11";
   default: return "rgba8";
   }
}

/* Storage format and size relative to the BC data for each BC format. */
void
bcn_describe_storage(struct wrapper_physical_device *pdev, char *buf, size_t size)
{
   static const struct { VkFormat f; const char *name; } fmts[] = {
      { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "bc1" }, { VK_FORMAT_BC2_UNORM_BLOCK, "bc2" },
      { VK_FORMAT_BC3_UNORM_BLOCK, "bc3" },      { VK_FORMAT_BC4_UNORM_BLOCK, "bc4" },
      { VK_FORMAT_BC4_SNORM_BLOCK, "bc4s" },     { VK_FORMAT_BC5_UNORM_BLOCK, "bc5" },
      { VK_FORMAT_BC5_SNORM_BLOCK, "bc5s" },     { VK_FORMAT_BC6H_UFLOAT_BLOCK, "bc6h" },
      { VK_FORMAT_BC6H_SFLOAT_BLOCK, "bc6hs" },  { VK_FORMAT_BC7_UNORM_BLOCK, "bc7" },
   };
   size_t n = snprintf(buf, size, "cpus=%ld", sysconf(_SC_NPROCESSORS_CONF));
   for (unsigned i = 0; i < sizeof(fmts) / sizeof(fmts[0]) && n < size; i++) {
      VkFormat img = get_format_for_bcn(pdev, fmts[i].f);
      double bc = get_block_size(fmts[i].f) / 2.0;
      n += snprintf(buf + n, size - n, " %s=%s(%.2fx)", fmts[i].name,
                    bcn_stored_name(img), bcn_stored_bits_per_texel(img) / bc);
   }
}

/* BC4 stored as ASTC luminance and BC5 as luminance + alpha sample as
 * (L, L, L, 1) and (L, L, L, A); compose the view swizzle so they read as
 * (r, 0, 0, 1) and (r, g, 0, 1) like the BC formats. */
void
bcn_view_swizzle(VkFormat bcn_format, VkFormat stored, VkComponentMapping *m)
{
   static const VkComponentSwizzle l[4] = {
      VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ZERO,
      VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
   };
   static const VkComponentSwizzle la[4] = {
      VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A,
      VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
   };
   const VkComponentSwizzle *map;
   if (!is_astc(stored))
      return;
   if (bcn_format == VK_FORMAT_BC4_UNORM_BLOCK)
      map = l;
   else if (bcn_format == VK_FORMAT_BC5_UNORM_BLOCK)
      map = la;
   else
      return;
   VkComponentSwizzle *c[4] = { &m->r, &m->g, &m->b, &m->a };
   for (int i = 0; i < 4; i++) {
      VkComponentSwizzle s = *c[i] == VK_COMPONENT_SWIZZLE_IDENTITY ?
         (VkComponentSwizzle)(VK_COMPONENT_SWIZZLE_R + i) : *c[i];
      if (s >= VK_COMPONENT_SWIZZLE_R && s <= VK_COMPONENT_SWIZZLE_A)
         s = map[s - VK_COMPONENT_SWIZZLE_R];
      *c[i] = s;
   }
}

/* Bytes needed to hold the transcoded upload for a w*h mip of this BCn format:
 * ASTC block bytes for ASTC targets, else linear decoded size. */
size_t
bcn_upload_size(VkFormat img, int w, int h)
{
   if (is_etc2_eac(img))
      return (size_t)((w + 3) / 4) * ((h + 3) / 4) * bcn_etc2_block_bytes(img);
   if (is_astc_6x6(img))
      return (size_t)((w + 5) / 6) * ((h + 5) / 6) * 16;
   if (is_astc_8x8(img))
      return (size_t)((w + 7) / 8) * ((h + 7) / 8) * 16;
   if (is_astc_4x4(img) || is_astc_hdr_4x4(img))
      return (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
   return (size_t)w * h * get_texel_size_for_format(img);
}

int 
get_texel_size_for_format(VkFormat format) 
{
   switch (format) {
      case VK_FORMAT_R16G16B16A16_SFLOAT:
         return 8;
      case VK_FORMAT_R8G8_UNORM:
      case VK_FORMAT_R8G8_SNORM:
         return 2;
      case VK_FORMAT_R8_UNORM:
      case VK_FORMAT_R8_SNORM:
         return 1;
      default:
         return 4;
   }
}

int
bcn_is_native(struct wrapper_physical_device *pdev, VkFormat format)
{
   if (pdev->emulate_bcn != 3 || format < VK_FORMAT_BC1_RGB_UNORM_BLOCK ||
       format > VK_FORMAT_BC7_SRGB_BLOCK)
      return 0;
   return (pdev->native_bcn_mask >> (format - VK_FORMAT_BC1_RGB_UNORM_BLOCK)) & 1;
}

int
is_emulated_bcn(struct wrapper_physical_device *pdev, VkFormat format)
{
   if (bcn_is_native(pdev, format))
      return 0;

   switch(format) {
      case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
      case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
      case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
      case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
      case VK_FORMAT_BC2_SRGB_BLOCK:
      case VK_FORMAT_BC2_UNORM_BLOCK:
      case VK_FORMAT_BC3_UNORM_BLOCK:
      case VK_FORMAT_BC3_SRGB_BLOCK:
      case VK_FORMAT_BC4_UNORM_BLOCK:
      case VK_FORMAT_BC4_SNORM_BLOCK:
      case VK_FORMAT_BC5_SNORM_BLOCK:
      case VK_FORMAT_BC5_UNORM_BLOCK:
      case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      case VK_FORMAT_BC6H_UFLOAT_BLOCK: 
      case VK_FORMAT_BC7_SRGB_BLOCK:
      case VK_FORMAT_BC7_UNORM_BLOCK:
         if (pdev->emulate_bcn > 1)
            return 1;
         else
            return 0;
         break;
      default:
         return 0;
   }
}

/* Disk cache entries are named by content only, so an entry produced on any
 * device (or by a server) matches on every other one:
 *   <src>_<w>x<h>_<xxh64 of the logical block rows>.<out>
 * <src> folds sRGB/UNORM (the transcode output is identical), <out> is the
 * storage format the wrapper picked (a4 = ASTC 4x4, a6 = ASTC 6x6, a8 = ASTC 8x8,
 * h4 = ASTC 4x4 HDR, rgba8 ...).
 * The hash walks the logical rows only, so a padded bufferRowLength yields the
 * same key as a tightly packed upload of the same mip. */
#define BCN_CACHE_HASH_SEED 1
/* Upload mode: larger mips keep only their .src; the server pack has them. */
#define BCN_CACHE_UPLOAD_ENTRY_MAX 1024

static const char *
bcn_cache_src_tag(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
      return "bc1";
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
   case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
      /* Do not reuse opaque BC1 entries written before alpha was preserved. */
      return "bc1a";
   case VK_FORMAT_BC2_UNORM_BLOCK:
   case VK_FORMAT_BC2_SRGB_BLOCK:
      return "bc2";
   case VK_FORMAT_BC3_UNORM_BLOCK:
   case VK_FORMAT_BC3_SRGB_BLOCK:
      return "bc3";
   case VK_FORMAT_BC4_UNORM_BLOCK:
      return "bc4";
   case VK_FORMAT_BC4_SNORM_BLOCK:
      return "bc4s";
   case VK_FORMAT_BC5_UNORM_BLOCK:
      return "bc5";
   case VK_FORMAT_BC5_SNORM_BLOCK:
      return "bc5s";
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
      return "bc6hu";
   case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      return "bc6hs";
   case VK_FORMAT_BC7_UNORM_BLOCK:
   case VK_FORMAT_BC7_SRGB_BLOCK:
      return "bc7";
   default:
      return NULL;
   }
}

static const char *
bcn_cache_out_tag(VkFormat image_format)
{
   if (is_astc_4x4(image_format))
      return "a4";
   if (is_astc_6x6(image_format))
      return "a6";
   if (is_astc_8x8(image_format))
      return "a8";
   if (is_astc_hdr_4x4(image_format))
      return "h4";
   switch (image_format) {
   case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
      return "e2";
   case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
   case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
      return "e2a";
   case VK_FORMAT_EAC_R11_UNORM_BLOCK:
      return "er11";
   case VK_FORMAT_EAC_R11_SNORM_BLOCK:
      return "er11s";
   case VK_FORMAT_EAC_R11G11_UNORM_BLOCK:
      return "erg11";
   case VK_FORMAT_EAC_R11G11_SNORM_BLOCK:
      return "erg11s";
   case VK_FORMAT_R8G8B8A8_UNORM:
   case VK_FORMAT_R8G8B8A8_SRGB:
      return "rgba8";
   case VK_FORMAT_R8G8_UNORM:
      return "rg8";
   case VK_FORMAT_R8G8_SNORM:
      return "rg8s";
   case VK_FORMAT_R8_UNORM:
      return "r8";
   case VK_FORMAT_R8_SNORM:
      return "r8s";
   case VK_FORMAT_R16G16B16A16_SFLOAT:
      return "rgba16f";
   default:
      return NULL;
   }
}

static uint64_t
bcn_cache_hash(const char *src, int block_x, int block_y, int block_x_src,
               int block_size)
{
   XXH64_state_t *state = XXH64_createState();
   if (!state)
      return 0;
   XXH64_reset(state, BCN_CACHE_HASH_SEED);
   size_t row = (size_t)block_x * block_size;
   size_t stride = (size_t)block_x_src * block_size;
   for (int by = 0; by < block_y; by++)
      XXH64_update(state, src + (size_t)by * stride, row);
   uint64_t hash = XXH64_digest(state);
   XXH64_freeState(state);
   return hash;
}

static char *
bcn_cache_filename(const char *dir, VkFormat src_format, VkFormat image_format,
                   int w, int h, const char *src, int block_x, int block_y,
                   int block_x_src, int block_size)
{
   const char *src_tag = bcn_cache_src_tag(src_format);
   const char *out_tag = bcn_cache_out_tag(image_format);
   if (!src_tag || !out_tag)
      return NULL;
   uint64_t hash = bcn_cache_hash(src, block_x, block_y, block_x_src, block_size);
   char *name = NULL;
   if (asprintf(&name, "%s/%s_%dx%d_%016llx.%s", dir, src_tag, w, h,
                (unsigned long long)hash, out_tag) < 0)
      return NULL;
   return name;
}

/* Server-made entries arrive zstd compressed. libzstd ships in the imagefs,
 * so resolve it lazily; without it compressed entries are simply misses. */
typedef size_t (*bcn_zstd_decompress_t)(void *, size_t, const void *, size_t);
typedef unsigned (*bcn_zstd_is_error_t)(size_t);
typedef unsigned long long (*bcn_zstd_frame_size_t)(const void *, size_t);

static bcn_zstd_decompress_t bcn_zstd_decompress;
static bcn_zstd_is_error_t bcn_zstd_is_error;
static bcn_zstd_frame_size_t bcn_zstd_frame_size;

static int
bcn_zstd_load(void)
{
   static int loaded = -1;
   if (loaded == -1) {
      void *lib = dlopen("libzstd.so.1", RTLD_LAZY);
      if (!lib)
         lib = dlopen("libzstd.so", RTLD_LAZY);
      if (lib) {
         bcn_zstd_decompress = (bcn_zstd_decompress_t)dlsym(lib, "ZSTD_decompress");
         bcn_zstd_is_error = (bcn_zstd_is_error_t)dlsym(lib, "ZSTD_isError");
         bcn_zstd_frame_size = (bcn_zstd_frame_size_t)dlsym(lib, "ZSTD_getFrameContentSize");
      }
      loaded = (bcn_zstd_decompress && bcn_zstd_is_error) ? 1 : 0;
      if (!loaded)
         WRAPPER_LOG(bcn, "No libzstd, compressed cache entries are misses");
   }
   return loaded;
}

static int
bcn_cache_read_zstd(const char *path, void *dst, size_t size, size_t file_size)
{
   if (file_size < 4 || !bcn_zstd_load())
      return 0;
   FILE *fp = fopen(path, "rb");
   if (!fp)
      return 0;
   unsigned char *buf = malloc(file_size);
   if (!buf) {
      fclose(fp);
      return 0;
   }
   size_t length = fread(buf, 1, file_size, fp);
   fclose(fp);
   int ok = 0;
   if (length == file_size && buf[0] == 0x28 && buf[1] == 0xB5 &&
       buf[2] == 0x2F && buf[3] == 0xFD) {
      unsigned long long content = bcn_zstd_frame_size ?
         bcn_zstd_frame_size(buf, length) : (unsigned long long)size;
      if (content == (unsigned long long)size ||
          content == ~0ULL || content == ~0ULL - 1) {
         size_t out = bcn_zstd_decompress(dst, size, buf, length);
         ok = !bcn_zstd_is_error(out) && out == size;
      }
      if (!ok)
         WRAPPER_LOG(bcn, "Failed to decompress texture %s from cache", path);
   }
   free(buf);
   return ok;
}

static int
bcn_cache_read(const char *path, void *dst, size_t size, int *raw)
{
   struct stat sb;
   *raw = 0;
   if (stat(path, &sb) != 0)
      return 0;
   FILE *fp = fopen(path, "rb");
   if (!fp)
      return 0;
   /* The zstd magic decides, not the size: a frame can be exactly raw size. */
   unsigned char magic[4];
   if (fread(magic, 1, 4, fp) == 4 && magic[0] == 0x28 && magic[1] == 0xB5 &&
       magic[2] == 0x2F && magic[3] == 0xFD) {
      fclose(fp);
      return bcn_cache_read_zstd(path, dst, size, (size_t)sb.st_size);
   }
   if ((size_t)sb.st_size != size) {
      fclose(fp);
      return 0;
   }
   *raw = 1;
   rewind(fp);
   size_t length = fread(dst, 1, size, fp);
   fclose(fp);
   if (length != size) {
      unlink(path);
      return 0;
   }
   return 1;
}

static void
bcn_cache_write(const char *path, const void *data, size_t size)
{
   char *tmp = NULL;
   if (asprintf(&tmp, "%s.%d.tmp", path, (int)getpid()) < 0)
      return;
   FILE *fp = fopen(tmp, "wb");
   if (!fp) {
      free(tmp);
      return;
   }
   size_t length = fwrite(data, 1, size, fp);
   fclose(fp);
   if (length == size && rename(tmp, path) == 0)
      WRAPPER_LOG(bcn, "Saved texture %s to cache", path);
   else {
      WRAPPER_LOG(bcn, "Failed to save texture %s to cache", path);
      unlink(tmp);
   }
   free(tmp);
}

/* Beside a device-made entry, keep the tightly packed source mip as
 * <key>.src so the app can hand it to the server for a better encode and
 * replace this entry later. */
static void
bcn_cache_write_source(const char *entry_path, const char *src, int block_x,
                       int block_y, int block_x_src, int block_size)
{
   if (!bcn_upload_enabled())
      return;
   const char *dot = strrchr(entry_path, '.');
   if (!dot || (strcmp(dot + 1, "a4") != 0 && strcmp(dot + 1, "a6") != 0 &&
                strcmp(dot + 1, "a8") != 0 && strcmp(dot + 1, "h4") != 0))
      return;
   size_t stem = (size_t)(dot - entry_path);
   char *path = malloc(stem + 5);
   if (!path)
      return;
   memcpy(path, entry_path, stem);
   memcpy(path + stem, ".src", 5);
   size_t row = (size_t)block_x * block_size;
   size_t stride = (size_t)block_x_src * block_size;
   if (stride == row) {
      bcn_cache_write(path, src, row * block_y);
   } else {
      char *tight = malloc(row * block_y);
      if (tight) {
         for (int by = 0; by < block_y; by++)
            memcpy(tight + (size_t)by * row, src + (size_t)by * stride, row);
         bcn_cache_write(path, tight, row * block_y);
         free(tight);
      }
   }
   free(path);
}

static int
bcn_cache_source_exists(const char *entry_path)
{
   const char *dot = strrchr(entry_path, '.');
   if (!dot)
      return 1;
   size_t stem = (size_t)(dot - entry_path);
   char *path = malloc(stem + 5);
   if (!path)
      return 1;
   memcpy(path, entry_path, stem);
   memcpy(path + stem, ".src", 5);
   int exists = access(path, F_OK) == 0;
   free(path);
   return exists;
}

/* BC texels as the ASTC encoder takes them: RGBA8 rows of w texels, with
 * BC4 in red and BC5 in red and green, or RGBA half texels for BC6H. */
static void
bcn_decode_for_astc(const char *src, int w, int h, int block_x_src, VkFormat format,
                    uint8_t *out)
{
   int hdr = format == VK_FORMAT_BC6H_UFLOAT_BLOCK || format == VK_FORMAT_BC6H_SFLOAT_BLOCK;
   int texel = hdr ? 8 : 4;
   struct bcn_decode_job job = {
      .src = src,
      .dst = out,
      .w = w,
      .h = h,
      .block_x = (w + 3) / 4,
      .block_x_src = block_x_src,
      .block_y = (h + 3) / 4,
      .dst_stride = w * texel,
      .texel_size = texel,
      .format = format,
      .for_astc = 1,
   };
   bcn_decode_dispatch(&job);
}

static int
bcn_astc_block_edge(VkFormat img)
{
   return is_astc_6x6(img) ? 6 : is_astc_8x8(img) ? 8 : 4;
}

static enum wrapper_astc_kind
bcn_astc_kind(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_BC4_UNORM_BLOCK:
      return WRAPPER_ASTC_L;
   case VK_FORMAT_BC5_UNORM_BLOCK:
      return WRAPPER_ASTC_LA;
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
   case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      return WRAPPER_ASTC_HDR_RGB;
   default:
      return WRAPPER_ASTC_RGBA;
   }
}

/* Mean squared error per channel of a BC7 block against 16 RGBA8 texels. */
float
wrapper_bcn_bc7_mse(const uint8_t blk[16], const uint8_t rgba[64])
{
   uint8_t t[64];
   bcdec_bc7(blk, t, 16);
   float e = 0.0f;
   for (int i = 0; i < 64; i++)
      e += (float)(t[i] - rgba[i]) * (float)(t[i] - rgba[i]);
   return e / 64.0f;
}

static void
astc_bits(uint8_t *o, unsigned pos, unsigned n, uint32_t v)
{
   for (unsigned i = 0; i < n; i++)
      if ((v >> i) & 1)
         o[(pos + i) >> 3] |= (uint8_t)(1u << ((pos + i) & 7));
}

static int
bcn_channel_constant(const uint8_t *v, int stride)
{
   for (int i = 1; i < 16; i++)
      if (v[i * stride] != v[0])
         return 0;
   return 1;
}

/* An ASTC 4x4 block taken straight from the endpoints and indices of a BC2 or
 * BC3 block with constant alpha (RGBA direct, 2-bit weights) or a BC5 block
 * with one constant channel (luminance + alpha direct, 3-bit weights, or
 * 4-bit for a six-value block without its 0 and 1 entries). Returns 0 when the
 * block does not map, and for a constant block. */
int
wrapper_bcn_astc4_direct(VkFormat format, const uint8_t *blk, uint8_t out[16])
{
   uint8_t t[64];
   uint32_t ev[8], wt[16], mode, cem, nv, wbits;
   switch (format) {
   case VK_FORMAT_BC2_UNORM_BLOCK:
   case VK_FORMAT_BC2_SRGB_BLOCK:
   case VK_FORMAT_BC3_UNORM_BLOCK:
   case VK_FORMAT_BC3_SRGB_BLOCK: {
      if (format == VK_FORMAT_BC2_UNORM_BLOCK || format == VK_FORMAT_BC2_SRGB_BLOCK)
         bcdec_bc2(blk, t, 16);
      else
         bcdec_bc3(blk, t, 16);
      if (!bcn_channel_constant(t + 3, 4) ||
          (bcn_channel_constant(t, 4) && bcn_channel_constant(t + 1, 4) &&
           bcn_channel_constant(t + 2, 4)))
         return 0;
      const uint8_t *c = blk + 8;
      uint32_t col[2] = { c[0] | (uint32_t)c[1] << 8, c[2] | (uint32_t)c[3] << 8 };
      uint32_t idx = c[4] | (uint32_t)c[5] << 8 | (uint32_t)c[6] << 16 | (uint32_t)c[7] << 24;
      uint32_t e[2][3];
      for (int k = 0; k < 2; k++) {
         uint32_t r = (col[k] >> 11) & 31, g = (col[k] >> 5) & 63, b = col[k] & 31;
         e[k][0] = (r << 3) | (r >> 2);
         e[k][1] = (g << 2) | (g >> 4);
         e[k][2] = (b << 3) | (b >> 2);
      }
      int swap = e[1][0] + e[1][1] + e[1][2] < e[0][0] + e[0][1] + e[0][2];
      static const uint8_t q4[4] = { 0, 3, 1, 2 };
      for (int i = 0; i < 16; i++) {
         uint32_t q = q4[(idx >> (2 * i)) & 3];
         wt[i] = swap ? 3 - q : q;
      }
      for (int ch = 0; ch < 3; ch++) {
         ev[ch * 2] = e[swap][ch];
         ev[ch * 2 + 1] = e[!swap][ch];
      }
      ev[6] = ev[7] = t[3];
      mode = 0x042;
      cem = 12;
      nv = 8;
      wbits = 2;
      break;
   }
   case VK_FORMAT_BC5_UNORM_BLOCK: {
      uint8_t r[16], g[16];
      bcdec_bc4(blk, r, 4, 0);
      bcdec_bc4(blk + 8, g, 4, 0);
      int rc = bcn_channel_constant(r, 1), gc = bcn_channel_constant(g, 1);
      if (rc == gc)
         return 0;
      const uint8_t *v = rc ? blk + 8 : blk;
      uint32_t e0 = v[0], e1 = v[1];
      uint64_t bits = 0;
      for (int i = 0; i < 6; i++)
         bits |= (uint64_t)v[2 + i] << (8 * i);
      int eight = e0 > e1;
      static const uint8_t q16[6] = { 0, 15, 3, 6, 9, 12 };
      for (int i = 0; i < 16; i++) {
         uint32_t k = (bits >> (3 * i)) & 7;
         if (!eight && k >= 6)
            return 0;
         wt[i] = eight ? (k == 0 ? 0 : k == 1 ? 7 : k - 1) : q16[k];
      }
      ev[0] = rc ? r[0] : e0;
      ev[1] = rc ? r[0] : e1;
      ev[2] = gc ? g[0] : e0;
      ev[3] = gc ? g[0] : e1;
      mode = eight ? 0x053 : 0x242;
      cem = 4;
      nv = 4;
      wbits = eight ? 3 : 4;
      break;
   }
   default:
      return 0;
   }
   memset(out, 0, 16);
   astc_bits(out, 0, 11, mode);
   astc_bits(out, 13, 4, cem);
   for (uint32_t i = 0; i < nv; i++)
      astc_bits(out, 17 + 8 * i, 8, ev[i]);
   for (uint32_t i = 0; i < 16; i++)
      for (uint32_t b = 0; b < wbits; b++)
         if ((wt[i] >> b) & 1)
            astc_bits(out, 127 - (i * wbits + b), 1, 1);
   return 1;
}

/* astcenc encode of tightly packed BC blocks (w x h texels) to the image's
 * ASTC format, on the given number of threads and at the given quality. */
int
wrapper_bcn_astc_encode_cpu(const void *blocks, int w, int h, VkFormat format, VkFormat img,
                            uint8_t *out, size_t len, unsigned threads, float quality)
{
   int hdr = bcn_astc_kind(format) == WRAPPER_ASTC_HDR_RGB;
   uint8_t *texels = malloc((size_t)w * h * (hdr ? 8 : 4));
   if (!texels)
      return -1;
   bcn_decode_for_astc(blocks, w, h, (w + 3) / 4, format, texels);
   int srgb = get_decode_format_for_bcn(format) == VK_FORMAT_R8G8B8A8_SRGB;
   int r = wrapper_astcenc_compress_threads(texels, w, h, is_astc_hdr_4x4(img) ? 4 :
                                            bcn_astc_block_edge(img), bcn_astc_kind(format),
                                            srgb, out, len, threads, quality);
   free(texels);
   return r;
}

void
wrapper_bcn_decode_for_astc(const void *blocks, int w, int h, int block_x_src, VkFormat format,
                            void *out)
{
   bcn_decode_for_astc(blocks, w, h, block_x_src, format, out);
}

void
decompress_bcn_format(void *srcBuffer, void *dstBuffer, int w, int h, int src_w,
                      VkFormat format, VkFormat img, int offset)
{
   static int wrapper_mark_bcn =  -1;
   static int wrapper_use_bcn_cache = -1;
   static const char *wrapper_cache_path = NULL;

   if (wrapper_mark_bcn == -1)
      wrapper_mark_bcn = getenv("WRAPPER_MARK_BCN") && atoi(getenv("WRAPPER_MARK_BCN"));

   if (wrapper_use_bcn_cache == -1)
      wrapper_use_bcn_cache = getenv("WRAPPER_USE_BCN_CACHE") ? atoi(getenv("WRAPPER_USE_BCN_CACHE")) : 1;

   if (wrapper_cache_path == NULL) {
      const char *env = getenv("WRAPPER_CACHE_PATH");
      wrapper_cache_path = (env && env[0]) ? env : wrapper_get_cache_dir();
   }

   int astc = is_astc(img) || is_astc_hdr_4x4(img);
   int etc2 = is_etc2_eac(img);
   int texel_size = get_texel_size_for_format(img);
   int block_size = get_block_size(format);
   int block_x = (w + 3) / 4;
   /* source row stride in blocks (bufferRowLength may pad rows wider than w) */
   int block_x_src = ((src_w > 0 ? src_w : w) + 3) / 4;
   int block_y = (h + 3) / 4;
   int stride = w * texel_size;
   int uncompressed_size = (int)bcn_upload_size(img, w, h);
   char *src = srcBuffer + offset;
   char *dst = dstBuffer;

   if (wrapper_mark_bcn && !astc && !etc2) {
      WRAPPER_LOG(bcn, "Filling %dx%d BCn %d texture with custom color", w, h, format);

      for (int i = 0; i < h; i++) {
         for (int j = 0; j < w; j++) {
            dst = dstBuffer + (i * stride) + (j * texel_size);
            
            switch(format) {
               case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
               case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
               case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
               case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
                  /* Yellow */
                  dst[0] = 0xFF;
                  dst[1] = 0xFF;
                  dst[2] = 0;
                  dst[3] = 255;
                  break;
               case VK_FORMAT_BC2_SRGB_BLOCK:
               case VK_FORMAT_BC2_UNORM_BLOCK:
                  /* Blue */
                  dst[0] = 0;
                  dst[1] = 0;
                  dst[2] = 0xFF;
                  dst[3] = 255;
                  break;
                case VK_FORMAT_BC3_UNORM_BLOCK:
                case VK_FORMAT_BC3_SRGB_BLOCK:
                  /* Light Blue */
                  dst[0] = 0;
                  dst[1] = 0xFF;
                  dst[2] = 0xFF;
                  dst[3] = 255;
                  break;
               case VK_FORMAT_BC4_UNORM_BLOCK:
               case VK_FORMAT_BC4_SNORM_BLOCK:
                  /* Red */
                  dst[0] = 0xFF;
                  break;
               case VK_FORMAT_BC5_UNORM_BLOCK:
               case VK_FORMAT_BC5_SNORM_BLOCK:
                  /* Green */
                  dst[0] = 0;
                  dst[1] = 0xFF;
                  break;
               case VK_FORMAT_BC6H_SFLOAT_BLOCK:
               case VK_FORMAT_BC6H_UFLOAT_BLOCK:
                  /* Purple */
                  dst[0] = 0x90;
                  dst[1] = 0x40;
                  dst[2] = 0xA0;
                  break;
               case VK_FORMAT_BC7_UNORM_BLOCK:
               case VK_FORMAT_BC7_SRGB_BLOCK:
                  /* Black */
                  dst[0] = 0xFF;
                  dst[1] = 0;
                  dst[2] = 0xFF;
                  dst[3] = 255;
                  break;
               default:
                  break;
            }
         }
      }

      return;
   }

   /* Optional disk cache of the transcoded output, keyed by a hash of the
    * compressed source. Skips decode+encode on subsequent loads. Only touched
    * when explicitly enabled, so there is zero overhead by default. */
   char *cache_filename = NULL;
   if (wrapper_use_bcn_cache && astc &&
       wrapper_bcn_cache_load(format, img, w, h, (const uint8_t *)src,
                              (size_t)block_x * block_size, (size_t)block_x_src * block_size,
                              block_y, dst, uncompressed_size))
      return;
   if (wrapper_use_bcn_cache) {
      CREATE_FOLDER(wrapper_cache_path, 0700);
      cache_filename = bcn_cache_filename(wrapper_cache_path, format,
         img, w, h, src, block_x, block_y, block_x_src,
         block_size);
      int cache_raw = 0;
      if (cache_filename &&
          bcn_cache_read(cache_filename, dst, uncompressed_size, &cache_raw)) {
         WRAPPER_LOG(bcn, "Restored texture %s from cache", cache_filename);
         if (cache_raw && w >= 8 && h >= 8 &&
             !bcn_cache_source_exists(cache_filename))
            bcn_cache_write_source(cache_filename, src, block_x, block_y,
                                   block_x_src, block_size);
         free(cache_filename);
         return;
      }
   }


   if (etc2) {
      struct bcn_decode_job job = {
         .src = src,
         .dst = (uint8_t *)dst,
         .w = w,
         .h = h,
         .block_x = block_x,
         .block_x_src = block_x_src,
         .block_y = block_y,
         .dst_stride = block_x * bcn_etc2_block_bytes(img),
         .texel_size = 4,
         .format = format,
         .for_astc = 0,
         .for_etc2 = 1,
      };
      bcn_decode_dispatch(&job);
   } else if (astc) {
      int hdr_in = bcn_astc_kind(format) == WRAPPER_ASTC_HDR_RGB;
      uint8_t *texels = malloc((size_t)w * h * (hdr_in ? 8 : 4));
      if (texels) {
         struct timespec t0, t1, t2;
         clock_gettime(CLOCK_MONOTONIC, &t0);
         bcn_decode_for_astc(src, w, h, block_x_src, format, texels);
         clock_gettime(CLOCK_MONOTONIC, &t1);
         int block = bcn_astc_block_edge(img);
         int srgb = get_decode_format_for_bcn(format) == VK_FORMAT_R8G8B8A8_SRGB;
         if (wrapper_astcenc_compress(texels, w, h, block, bcn_astc_kind(format), srgb,
                                      (uint8_t *)dst, uncompressed_size))
            WRAPPER_LOG(error, "BCn: ASTC encode of a %dx%d %d texture failed", w, h, format);
         clock_gettime(CLOCK_MONOTONIC, &t2);
         if (w * h >= 1024 * 1024)
            wrapper_diag_append("[BCN] cpu %s %dx%d -> astc %dx%d: decode %.1f ms, encode %.1f ms\n",
                                bcn_format_name(format), w, h, block, block,
                                (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6,
                                (t2.tv_sec - t1.tv_sec) * 1e3 + (t2.tv_nsec - t1.tv_nsec) / 1e6);
         free(texels);
      }
   } else {
      WRAPPER_LOG(bcn, "Decompressing %dx%d BCN %d texture", w, h, format);

      struct bcn_decode_job job = {
         .src = src,
         .dst = (uint8_t *)dst,
         .w = w,
         .h = h,
         .block_x = block_x,
         .block_x_src = block_x_src,
         .block_y = block_y,
         .dst_stride = stride,
         .texel_size = texel_size,
         .format = format,
         .for_astc = 0,
      };
      bcn_decode_dispatch(&job);
   }

   if (wrapper_use_bcn_cache && cache_filename) {
      if (!bcn_upload_enabled() ||
          (w <= BCN_CACHE_UPLOAD_ENTRY_MAX && h <= BCN_CACHE_UPLOAD_ENTRY_MAX))
         bcn_cache_write(cache_filename, dst, uncompressed_size);
      if (w >= 8 && h >= 8)
         bcn_cache_write_source(cache_filename, src, block_x, block_y, block_x_src, block_size);
   }

   free(cache_filename);
   
}

/* Policy maxdim: emulated BCn images whose base level exceeds it drop their
 * top mips so the stored base is <= maxdim. 0 = off. */
int
bcn_max_dim(void)
{
   pthread_once(&bcn_pol_once, bcn_policy_parse);
   return (int)bcn_pol.maxdim;
}

/* Levels to drop from an emulated BCn image (caller checks the format): 2D,
 * sampled with at most transfer src/dst besides, not sparse/aliased, and with
 * a full chain or more than mip_drop + 1 levels. */
uint32_t
bcn_cap_mip_drop(const VkImageCreateInfo *ci)
{
   uint32_t cap = (uint32_t)bcn_max_dim();
   if (!cap || ci->imageType != VK_IMAGE_TYPE_2D)
      return 0;
   if (!(ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
       (ci->usage & ~(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT)))
      return 0;
   if (ci->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT |
                    VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                    VK_IMAGE_CREATE_SPARSE_ALIASED_BIT |
                    VK_IMAGE_CREATE_ALIAS_BIT))
      return 0;
   uint32_t w = ci->extent.width, h = ci->extent.height, k = 0;
   while ((w >> k) > cap || (h >> k) > cap)
      k++;
   if (!k)
      return 0;
   uint32_t full = 1;
   while (((w > h ? w : h) >> full) > 0)
      full++;
   if (ci->mipLevels < full && ci->mipLevels <= k + 1)
      return 0;
   return k;
}

/* Remap a mip range onto the capped image; false when it only covers dropped
 * levels. VK_REMAINING_MIP_LEVELS stays. */
bool
bcn_cap_range(uint32_t mip_drop, VkImageSubresourceRange *range)
{
   if (!mip_drop)
      return true;
   uint32_t base = range->baseMipLevel;
   uint32_t new_base = base > mip_drop ? base - mip_drop : 0;
   if (range->levelCount != VK_REMAINING_MIP_LEVELS) {
      uint32_t end = base + range->levelCount;
      if (end <= mip_drop)
         return false;
      range->levelCount = end - mip_drop - new_base;
   }
   range->baseMipLevel = new_base;
   return true;
}

/* Copies into dropped levels are removed, the rest move down by mip_drop.
 * Returns the number of regions kept in kept[]. */
uint32_t
bcn_cap_copy_regions(uint32_t mip_drop, const VkBufferImageCopy *regions,
                     uint32_t count, VkBufferImageCopy *kept)
{
   uint32_t n = 0;
   for (uint32_t i = 0; i < count; i++) {
      if (regions[i].imageSubresource.mipLevel < mip_drop)
         continue;
      kept[n] = regions[i];
      kept[n].imageSubresource.mipLevel -= mip_drop;
      n++;
   }
   return n;
}

/* WRAPPER_BCN_UPLOAD=1: leave .src sidecars and needs_full_res for the server. */
int
bcn_upload_enabled(void)
{
   static int on = -1;
   if (on == -1) {
      const char *e = getenv("WRAPPER_BCN_UPLOAD");
      on = e && !strcmp(e, "1");
   }
   return on;
}

int
bcn_cache_enabled(void)
{
   static int on = -1;
   if (on == -1)
      on = getenv("WRAPPER_USE_BCN_CACHE") ? atoi(getenv("WRAPPER_USE_BCN_CACHE")) : 1;
   return on;
}

/* A dropped (capped) mip is never transcoded, but its .src still goes beside
 * its cache key so the server pack stays complete for uncapped devices. */
void
bcn_cache_note_source(void *srcBuffer, int w, int h, int src_w,
                      VkFormat format, VkFormat img, int offset)
{
   if (!bcn_cache_enabled() || !bcn_upload_enabled() || w < 8 || h < 8)
      return;
   const char *env = getenv("WRAPPER_CACHE_PATH");
   const char *dir = (env && env[0]) ? env : wrapper_get_cache_dir();
   char *src = (char *)srcBuffer + offset;
   int block_size = get_block_size(format);
   int block_x = (w + 3) / 4;
   int block_y = (h + 3) / 4;
   int block_x_src = ((src_w > 0 ? src_w : w) + 3) / 4;
   CREATE_FOLDER(dir, 0700);
   char *name = bcn_cache_filename(dir, format, img, w, h,
                                   src, block_x, block_y, block_x_src, block_size);
   if (name && !bcn_cache_source_exists(name))
      bcn_cache_write_source(name, src, block_x, block_y, block_x_src, block_size);
   free(name);
}

/* SPIR-V scan, independent of the Mali passes: a shader that takes the size or
 * level count of a 2D sampled image (Dim 2D, MS 0, Sampled 1) or fetches its
 * texels sees capped extents. The first one leaves <cache>/needs_full_res.
 * Returns 1 once such a shader has been seen. */
#define SPV_OP_UNDEF                  1
#define SPV_OP_TYPE_IMAGE             25
#define SPV_OP_TYPE_SAMPLED_IMAGE     27
#define SPV_OP_FUNCTION_PARAMETER     55
#define SPV_OP_LOAD                   61
#define SPV_OP_COPY_OBJECT            83
#define SPV_OP_SAMPLED_IMAGE          86
#define SPV_OP_IMAGE_FETCH            95
#define SPV_OP_IMAGE                  100
#define SPV_OP_IMAGE_QUERY_SIZE_LOD   103
#define SPV_OP_IMAGE_QUERY_SIZE       104
#define SPV_OP_IMAGE_QUERY_LEVELS     106
#define SPV_OP_SELECT                 169
#define SPV_OP_PHI                    245

static int bcn_full_res_seen;

static int
bcn_spirv_needs_full_res(const uint32_t *code, size_t words)
{
   if (words < 5 || code[0] != 0x07230203)
      return 0;
   uint32_t bound = code[3];
   if (!bound || bound > (1u << 22))
      return 0;
   uint8_t *kind = calloc(bound, 1);      /* type id: 1 = 2D sampled image */
   uint32_t *vtype = calloc(bound, 4);    /* value id -> type id */
   int hit = 0;
   if (!kind || !vtype)
      goto out;
   for (size_t i = 5; i < words && !hit;) {
      uint32_t op = code[i] & 0xFFFF, n = code[i] >> 16;
      if (!n || i + n > words)
         break;
      const uint32_t *in = code + i;
      switch (op) {
      case SPV_OP_TYPE_IMAGE:
         if (n >= 8 && in[1] < bound)
            kind[in[1]] = (in[3] == 1 && in[6] == 0 && in[7] == 1) ? 1 : 2;
         break;
      case SPV_OP_TYPE_SAMPLED_IMAGE:
         if (n >= 3 && in[1] < bound && in[2] < bound)
            kind[in[1]] = kind[in[2]];
         break;
      case SPV_OP_UNDEF:
      case SPV_OP_FUNCTION_PARAMETER:
      case SPV_OP_LOAD:
      case SPV_OP_COPY_OBJECT:
      case SPV_OP_SAMPLED_IMAGE:
      case SPV_OP_IMAGE:
      case SPV_OP_SELECT:
      case SPV_OP_PHI:
         if (n >= 3 && in[2] < bound)
            vtype[in[2]] = in[1];
         break;
      case SPV_OP_IMAGE_FETCH:
      case SPV_OP_IMAGE_QUERY_SIZE_LOD:
      case SPV_OP_IMAGE_QUERY_SIZE:
      case SPV_OP_IMAGE_QUERY_LEVELS:
         if (n >= 4 && in[3] < bound && vtype[in[3]] < bound &&
             kind[vtype[in[3]]] == 1)
            hit = 1;
         break;
      default:
         break;
      }
      i += n;
   }
out:
   free(kind);
   free(vtype);
   return hit;
}

int
bcn_scan_shader(const uint32_t *code, size_t size)
{
   if (!bcn_upload_enabled())
      return 0;
   if (__atomic_load_n(&bcn_full_res_seen, __ATOMIC_RELAXED))
      return 1;
   if (!code || !bcn_spirv_needs_full_res(code, size / 4))
      return 0;
   if (__atomic_exchange_n(&bcn_full_res_seen, 1, __ATOMIC_RELAXED))
      return 1;
   const char *env = getenv("WRAPPER_CACHE_PATH");
   const char *dir = (env && env[0]) ? env : wrapper_get_cache_dir();
   char *path = NULL;
   if (asprintf(&path, "%s/needs_full_res", dir) >= 0) {
      FILE *fp = fopen(path, "wb");
      if (fp)
         fclose(fp);
      WRAPPER_LOG(info, "Shader reads 2D sampled image size/texels, %s %s",
                  fp ? "marked" : "could not mark", path);
      free(path);
   }
   return 1;
}

void
wrapper_bcn_decode_bc2_block(const uint8_t blk[16], uint8_t rgba[64])
{
   bcdec_bc2(blk, rgba, 16);
}
