#ifndef WRAPPER_BCDEC_H
#define WRAPPER_BCDEC_H

#include "wrapper_private.h"

VkFormat
get_format_for_bcn(struct wrapper_physical_device *pdev, VkFormat bcn_format);

/* 4x4-class formats are stored decoded from now on (the 4x4 encoder is unusable) */
void
wrapper_bcn_store_4x4_decoded(void);

void
wrapper_bcn_decode_bc2_block(const uint8_t blk[16], uint8_t rgba[64]);

VkFormat
get_decode_format_for_bcn(VkFormat bcn_format);

int
is_astc_4x4(VkFormat format);

int
is_astc_6x6(VkFormat format);

int
is_astc_8x8(VkFormat format);

int
is_astc(VkFormat format);

int
is_astc_hdr_4x4(VkFormat format);

int
is_etc2_eac(VkFormat format);

int
bcn_etc2_block_bytes(VkFormat format);

int
bcn_policy_etc2(void);

VkFormat
bcn_image_format(struct wrapper_physical_device *pdev, VkFormat format, VkImageCreateFlags flags);

VkResult
bcn_substitute_view_formats(struct wrapper_physical_device *pdev, VkImageCreateFlags flags,
                            const void **chain, void **storage);

const char *
bcn_policy_desc(void);

int
bcn_policy_bc6h_hdr(void);

void
bcn_set_astc_hdr(int on);

void
bcn_set_vendor(uint32_t vendor);

int
bcn_scan_shader(const uint32_t *code, size_t size);

void
bcn_describe_storage(struct wrapper_physical_device *pdev, char *buf, size_t size);

void
bcn_view_swizzle(VkFormat bcn_format, VkFormat stored, VkComponentMapping *m);

size_t
bcn_upload_size(VkFormat img, int w, int h);

int
get_texel_size_for_format(VkFormat format);

int
bcn_is_native(struct wrapper_physical_device *pdev, VkFormat format);

int
is_emulated_bcn(struct wrapper_physical_device *pdev, VkFormat format);

int
bcn_max_dim(void);

uint32_t
bcn_cap_mip_drop(const VkImageCreateInfo *ci);

bool
bcn_cap_range(uint32_t mip_drop, VkImageSubresourceRange *range);

uint32_t
bcn_cap_copy_regions(uint32_t mip_drop, const VkBufferImageCopy *regions,
                     uint32_t count, VkBufferImageCopy *kept);

int
bcn_cache_enabled(void);

int
bcn_upload_enabled(void);

void
bcn_cache_note_source(void *srcBuffer, int w, int h, int src_w,
                      VkFormat format, VkFormat img, int offset);

float
wrapper_bcn_bc7_mse(const uint8_t blk[16], const uint8_t rgba[64]);

int
wrapper_bcn_astc4_direct(VkFormat format, const uint8_t *blk, uint8_t out[16]);

void
wrapper_bcn_decode_for_astc(const void *blocks, int w, int h, int block_x_src, VkFormat format,
                            void *out);

int
wrapper_bcn_astc_encode_cpu(const void *blocks, int w, int h, VkFormat format, VkFormat img,
                            uint8_t *out, size_t len, unsigned threads, float quality);

void
decompress_bcn_format(void *srcBuffer, void *dstBuffer, int w, int h, int src_w,
                      VkFormat format, VkFormat img, int offset);

#endif
