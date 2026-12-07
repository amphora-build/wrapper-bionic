/*
 * Android Vulkan HAL (HMI) entrypoint for wrapper-bionic.
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include <hardware/hardware.h>
#include <hardware/hwvulkan.h>

#include "util/macros.h"
#include "wrapper_entrypoints.h"
#include "wrapper_private.h"

static int wrapper_hal_open(const struct hw_module_t *mod,
                            const char *id,
                            struct hw_device_t **dev);
static int wrapper_hal_close(struct hw_device_t *dev);

static_assert(HWVULKAN_DISPATCH_MAGIC == ICD_LOADER_MAGIC, "");

static struct hw_module_methods_t wrapper_hal_module_methods = {
   .open = wrapper_hal_open,
};

PUBLIC struct hwvulkan_module_t HAL_MODULE_INFO_SYM = {
   .common = {
      .tag = HARDWARE_MODULE_TAG,
      .module_api_version = HWVULKAN_MODULE_API_VERSION_0_1,
      .hal_api_version = HARDWARE_MAKE_API_VERSION(1, 0),
      .id = HWVULKAN_HARDWARE_MODULE_ID,
      .name = "Amphora Vulkan Wrapper HAL",
      .author = "GameNative / Mesa / Amphora",
      .methods = &wrapper_hal_module_methods,
   },
};

static int
wrapper_hal_open(const struct hw_module_t *mod,
                 const char *id,
                 struct hw_device_t **dev)
{
   assert(mod == &HAL_MODULE_INFO_SYM.common);
   assert(strcmp(id, HWVULKAN_DEVICE_0) == 0);

   hwvulkan_device_t *hal_dev = (hwvulkan_device_t *)calloc(1, sizeof(*hal_dev));
   if (!hal_dev)
      return -1;

   *hal_dev = (hwvulkan_device_t){
      .common = {
         .tag = HARDWARE_DEVICE_TAG,
         .version = HWVULKAN_DEVICE_API_VERSION_0_1,
         .module = &HAL_MODULE_INFO_SYM.common,
         .close = wrapper_hal_close,
      },
      .EnumerateInstanceExtensionProperties =
         wrapper_EnumerateInstanceExtensionProperties,
      .CreateInstance = wrapper_CreateInstance,
      .GetInstanceProcAddr = wrapper_GetInstanceProcAddr,
   };

   *dev = &hal_dev->common;
   return 0;
}

static int
wrapper_hal_close(struct hw_device_t *dev)
{
   free(dev);
   return 0;
}
