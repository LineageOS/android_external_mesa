/*
 * Copyright © 2024 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */

#include "nvkmd_nvgpu.h"

#include "vk_log.h"

#include <fcntl.h>
#include <xf86drm.h>
#include "drm-uapi/nvgpu-as.h"
#include "util/u_memory.h"
#include "vulkan/vulkan_core.h"
#include <sys/ioctl.h>

#define NV_LINUX

#include "drm-uapi/nvmap.h"
#include "drm-uapi/nvgpu-ctrl.h"

VkResult
nvkmd_nvgpu_create_dev(struct nvkmd_pdev *_pdev,
                         struct vk_object_base *log_obj,
                         struct nvkmd_dev **dev_out)
{
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(_pdev);

   struct nvkmd_nvgpu_dev *dev = CALLOC_STRUCT(nvkmd_nvgpu_dev);
   if (dev == NULL)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   dev->base.ops = &nvkmd_nvgpu_dev_ops;
   dev->base.pdev = &pdev->base;
   dev->base.va_start = 0;
   dev->base.va_end = NVKMD_NVGPU_REPLAY_HEAP_END;

   dev->ctrl_fd = pdev->ctrl_fd;
   dev->nvmap_fd = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
   // dev->modeset_fd = open("/dev/nvidia-modeset", O_RDWR | O_CLOEXEC);
   // dev->host1x_fd = open("/dev/host1x-fence");

   list_inithead(&dev->base.mems);
   simple_mtx_init(&dev->base.mems_mutex, mtx_plain);

   struct nvmap_available_heaps heaps = {.heaps = 1345};
   if (ioctl(dev->nvmap_fd, NVMAP_IOC_GET_AVAILABLE_HEAPS, &heaps) == -1) {
      printf("failed to NVMAP_IOC_GET_AVAILABLE_HEAPS %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   // I don't think I need it at all
   // struct NvKmsIoctlParams alloc_dev = {
   //    .cmd = NVKMS_IOCTL_ALLOC_DEVICE,
   //    .address = (NvU64)&alloc_dev_cmd,
   //    .size = sizeof(alloc_dev_cmd),
   // };
   // if (ioctl(dev->modeset_fd, NVKMS_IOCTL_IOWR, &alloc_dev) == -1) {
   //    printf("failed to NVKMS_IOCTL_ALLOC_DEVICE %d\n", errno);
   //    // return VK_ERROR_UNKNOWN;
   // }

   // NVGPU_GPU_IOCTL_GET_TPC_MASKS // TODO
   // NVGPU_GPU_IOCTL_GET_GPC_LOCAL_TO_PHYSICAL_MAP // TODO
   // NVGPU_GPU_IOCTL_GET_GPC_LOCAL_TO_LOGICAL_MAP // TODO
   // NVGPU_GPU_IOCTL_GET_FBP_L2_MASKS // TODO
   

   // list_inithead(&dev->base.mems);
   // simple_mtx_init(&dev->base.mems_mutex, mtx_plain);

   // drmDevicePtr drm_device = NULL;
   // int ret = drmGetDeviceFromDevId(pdev->base.drm.render_dev, 0, &drm_device);
   // if (ret != 0) {
   //    FREE(dev);
   //    return vk_errorf(log_obj, VK_ERROR_INITIALIZATION_FAILED,
   //                     "Failed to get DRM device: %m");
   // }

   // dev->ws_dev = NVGPU_ws_device_new(drm_device);
   // drmFreeDevice(&drm_device);
   // if (dev->ws_dev == NULL) {
   //    FREE(dev);
   //    return vk_errorf(log_obj, VK_ERROR_INITIALIZATION_FAILED,
   //                     "Failed to get DRM device: %m");
   // }

   struct nvgpu_alloc_as_args args = {
      .flags = NVGPU_GPU_IOCTL_ALLOC_AS_FLAGS_UNIFIED_VA,
      .va_range_start = NVKMD_NVGPU_HEAP_START, // 0x0000000004000000,
      .va_range_end   = NVKMD_NVGPU_HEAP_END, // 0x0000002000000000,
   };
   if (ioctl(dev->ctrl_fd, NVGPU_GPU_IOCTL_ALLOC_AS, &args) == -1) {
      printf("failed to NVGPU_GPU_IOCTL_ALLOC_AS %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   dev->heap_as_fd = args.as_fd;

   struct nvgpu_as_get_va_regions_args get_va_args = {};
   if (ioctl(dev->heap_as_fd, NVGPU_AS_IOCTL_GET_VA_REGIONS, &get_va_args) == -1) {
      printf("failed to NVGPU_AS_IOCTL_GET_VA_REGIONS %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   dev->regions_size = get_va_args.buf_size;
   dev->regions = CALLOC(get_va_args.buf_size, sizeof(struct nvgpu_as_va_region));
   get_va_args.buf_addr = (__u64)dev->regions;

   if (ioctl(dev->heap_as_fd, NVGPU_AS_IOCTL_GET_VA_REGIONS, &get_va_args) == -1) {
      printf("failed to NVGPU_AS_IOCTL_GET_VA_REGIONS %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   // still unsure what this is for...
   // struct nvgpu_as_get_sync_ro_map_args get_sync_ro_args = {};
   // if (ioctl(dev->heap_as_fd, NVGPU_AS_IOCTL_GET_SYNC_RO_MAP, &get_sync_ro_args) == -1) {
   //    printf("failed to NVGPU_AS_IOCTL_GET_SYNC_RO_MAP %d\n", errno);
   //    return VK_ERROR_UNKNOWN;
   // }

   // dev->next_syncpt = 0;
   // dev->max_syncpts = get_sync_ro_args.num_syncpoints;

   simple_mtx_init(&dev->heap_mutex, mtx_plain);

   STATIC_ASSERT(NVKMD_NVGPU_HEAP_START < NVKMD_NVGPU_HEAP_END);
   util_vma_heap_init(&dev->heap, NVKMD_NVGPU_HEAP_START,
                      NVKMD_NVGPU_HEAP_END - NVKMD_NVGPU_HEAP_START);

   STATIC_ASSERT(NVKMD_NVGPU_REPLAY_HEAP_START <
                    NVKMD_NVGPU_REPLAY_HEAP_END);
   util_vma_heap_init(&dev->replay_heap,
      NVKMD_NVGPU_REPLAY_HEAP_START,
      NVKMD_NVGPU_REPLAY_HEAP_END - NVKMD_NVGPU_REPLAY_HEAP_START);

   *dev_out = &dev->base;

   return VK_SUCCESS;
}

static void
nvkmd_nvgpu_dev_destroy(struct nvkmd_dev *_dev)
{
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(_dev);

   // NVGPU_ws_device_destroy(dev->ws_dev);
   FREE(dev);
}

static inline uint64_t
nvkmd_nvgpu_dev_get_gpu_timestamp(struct nvkmd_dev *_dev)
{
   // return NVGPU_ws_device_timestamp(dev->ws_dev);
   printf("umimpl: nvkmd_nvgpu_dev_get_gpu_timestamp\n");
   return 0;
}

static int
nvkmd_nvgpu_dev_get_drm_fd(struct nvkmd_dev *_dev)
{
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(_dev->pdev);

   // printf("umimpl: nvkmd_nvgpu_dev_get_drm_fd\n");
   return pdev->render_fd;
   // return dev->ws_dev->fd;
   // return -1;
}

const struct nvkmd_dev_ops nvkmd_nvgpu_dev_ops = {
   .destroy = nvkmd_nvgpu_dev_destroy,
   .get_gpu_timestamp = nvkmd_nvgpu_dev_get_gpu_timestamp,
   .get_drm_fd = nvkmd_nvgpu_dev_get_drm_fd,
   .alloc_mem = nvkmd_nvgpu_alloc_mem,
   .alloc_tiled_mem = nvkmd_nvgpu_alloc_tiled_mem,
   .import_dma_buf = nvkmd_nvgpu_import_dma_buf,
   .alloc_va = nvkmd_nvgpu_alloc_va,
   .create_ctx = nvkmd_nvgpu_create_ctx,
};
