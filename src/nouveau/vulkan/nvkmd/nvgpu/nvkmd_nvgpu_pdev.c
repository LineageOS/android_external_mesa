/*
 * Copyright © 2024 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */

#include "nvkmd_nvgpu.h"

#include "nouveau_device.h"
#include "nvkmd/nvkmd.h"
#include "util/os_misc.h"
#include "util/cache_ops.h"
#include "util/log.h"
#include "util/u_debug.h"
#include "vk_log.h"

#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <xf86drm.h>

#include "drm-uapi/nvgpu-ctrl.h"

static bool
drm_device_is_tegra(const char *path)
{
   int fd = open(path, O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return false;

   drmVersionPtr ver = drmGetVersion(fd);
   if (!ver) {
      close(fd);
      return false;
   }

   const bool is_nouveau = !strncmp("tegra", ver->name, ver->name_len);

   drmFreeVersion(ver);
   close(fd);

   return is_nouveau;
}

/* On Tegra, the GPU (nvgpu, driven through the host1x "tegra" DRM node) and
 * the display engine (nvidia-drm, a separate platform DRM device) are one SoC
 * sharing system memory.  Compositors render and import through the
 * nvidia-drm node, so report that device's nodes as ours; otherwise WSI
 * treats the compositor as a different GPU and falls back to LINEAR PRIME
 * blits, which NVIDIA's EGL only accepts as external-only textures.
 *
 * Returns true and fills primary/render dev_t if a display device is found.
 */
static bool
find_tegra_display_drm_device(dev_t *primary_dev, dev_t *render_dev)
{
   drmDevicePtr devices[64];
   int n = drmGetDevices2(0, devices, ARRAY_SIZE(devices));
   bool found = false;

   for (int i = 0; i < n && !found; i++) {
      drmDevicePtr d = devices[i];
      if (d->bustype != DRM_BUS_PLATFORM || !d->deviceinfo.platform)
         continue;

      char **compat = d->deviceinfo.platform->compatible;
      bool is_display = false;
      for (int j = 0; compat && compat[j]; j++) {
         if (!strncmp(compat[j], "nvidia,", 7) && strstr(compat[j], "-display"))
            is_display = true;
      }
      if (!is_display)
         continue;

      struct stat st;
      if ((d->available_nodes & (1 << DRM_NODE_PRIMARY)) &&
          !stat(d->nodes[DRM_NODE_PRIMARY], &st))
         *primary_dev = st.st_rdev;
      if ((d->available_nodes & (1 << DRM_NODE_RENDER)) &&
          !stat(d->nodes[DRM_NODE_RENDER], &st))
         *render_dev = st.st_rdev;
      found = *primary_dev != 0 || *render_dev != 0;
   }

   if (n > 0)
      drmFreeDevices(devices, n);
   return found;
}

static uint8_t
max_warps_per_mp_for_sm(uint8_t sm)
{
   switch (sm) {
   case 10:
   case 11:
      return 24;
   case 12:
   case 13:
   case 75:
      return 32;
   case 20:
   case 21:
   case 86:
   case 87:
   case 89:
      return 48;
   case 30:
   case 32:
   case 35:
   case 37:
   case 50:
   case 52:
   case 53:
   case 60:
   case 61:
   case 62:
   case 70:
   case 72:
   case 80:
   case 90:
      return 64;
   default:
      assert(!"unkown SM version");
      // return the biggest known value
      return 64;
   }
}

static uint8_t
sm_for_chipset(uint16_t chipset)
{
   if (chipset >= 0x190)
      return 89;
   // GH100 is older than AD10X, but is SM90
   else if (chipset >= 0x180)
      return 90;
   else if (chipset == 0x17b)
      return 87;
   else if (chipset >= 0x172)
      return 86;
   else if (chipset >= 0x170)
      return 80;
   else if (chipset >= 0x160)
      return 75;
   else if (chipset >= 0x14b)
      return 72;
   else if (chipset >= 0x140)
      return 70;
   else if (chipset >= 0x13b)
      return 62;
   else if (chipset >= 0x132)
      return 61;
   else if (chipset >= 0x130)
      return 60;
   else if (chipset >= 0x12b)
      return 53;
   else if (chipset >= 0x120)
      return 52;
   else if (chipset >= 0x110)
      return 50;
   // TODO: 37
   else if (chipset >= 0x0f0)
      return 35;
   else if (chipset >= 0x0ea)
      return 32;
   else if (chipset >= 0x0e0)
      return 30;
   // GF110 is SM20
   else if (chipset == 0x0c8)
      return 20;
   else if (chipset >= 0x0c1)
      return 21;
   else if (chipset >= 0x0c0)
      return 20;
   else if (chipset >= 0x0a3)
      return 12;
   // GT200 is SM13
   else if (chipset >= 0x0a0)
      return 13;
   else if (chipset >= 0x080)
      return 11;
   // this has to be == because 0x63 is older than 0x50 and has no compute
   else if (chipset == 0x050)
      return 10;
   // no compute
   return 0x00;
}

static uint8_t
mp_per_tpc_for_chipset(uint16_t chipset)
{
   // GP100 is special and has two, otherwise it's a Volta and newer thing to have two
   if (chipset == 0x130 || chipset >= 0x140)
      return 2;
   return 1;
}

VkResult
nvkmd_nvgpu_try_create_pdev(struct _drmDevice *drm_device,
                              struct vk_object_base *log_obj,
                              enum nvk_debug debug_flags,
                              struct nvkmd_pdev **pdev_out)
{
   if (!(drm_device->available_nodes & (1 << DRM_NODE_RENDER)))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   switch (drm_device->bustype) {
   case DRM_BUS_HOST1X: {
      const char *compat_prefix = "nvidia,";
      bool found = false;
      for (int i = 0; drm_device->deviceinfo.platform->compatible[i] != NULL; i++) {
         if (strncmp(drm_device->deviceinfo.platform->compatible[0], compat_prefix, strlen(compat_prefix)) == 0) {
            found = true;
            break;
         }
      }
      if (!found)
         return VK_ERROR_INCOMPATIBLE_DRIVER;
      break;
   }

   default:
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   if (!drm_device_is_tegra(drm_device->nodes[DRM_NODE_RENDER]))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   // struct nouveau_ws_device *ws_dev = nouveau_ws_device_new(drm_device);
//    if (!ws_dev)
//       return VK_ERROR_INCOMPATIBLE_DRIVER;

//    if (!ws_dev->has_vm_bind) {
//       nouveau_ws_device_destroy(ws_dev);
//       /* NVK Requires a Linux kernel version 6.6 or later */
//       return VK_ERROR_INCOMPATIBLE_DRIVER;
//    }

   struct stat st;
   if (stat(drm_device->nodes[DRM_NODE_RENDER], &st)) {
      // nouveau_ws_device_destroy(ws_dev);
      return vk_errorf(log_obj, VK_ERROR_INITIALIZATION_FAILED,
                       "fstat() failed on %s: %m",
                       drm_device->nodes[DRM_NODE_RENDER]);
   }

   struct nvkmd_nvgpu_pdev *pdev = CALLOC_STRUCT(nvkmd_nvgpu_pdev);
   if (pdev == NULL) {
      // nouveau_ws_device_destroy(ws_dev);
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   pdev->ctrl_fd = open("/dev/nvgpu/igpu0/ctrl", O_RDWR | O_CLOEXEC);

   struct nvgpu_gpu_characteristics chars  = {};
   struct nvgpu_gpu_get_characteristics chars_get = {
      .gpu_characteristics_buf_addr = (__u64)&chars,
      .gpu_characteristics_buf_size = sizeof(chars),
   };
   if (ioctl(pdev->ctrl_fd, NVGPU_GPU_IOCTL_GET_CHARACTERISTICS, &chars_get) == -1) {
      printf("failed to NVGPU_GPU_IOCTL_GET_CHARACTERISTICS %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   pdev->base.ops = &nvkmd_nvgpu_pdev_ops;
   pdev->base.debug_flags = debug_flags;
   /* nvgpu splits the chip ID: gpuId = arch | impl (GA10B = 0x170 | 0xB). */
   const uint16_t chipset = chars.arch | chars.impl;
   const uint8_t sm = sm_for_chipset(chipset);

   pdev->base.dev_info = (struct nv_device_info) {
    .type = NV_DEVICE_TYPE_SOC,
    .device_name = "NVIDIA Tegra Orin",
    .sm = sm,
    .chipset = chipset,
    .gpc_count = chars.num_gpc,
    .tpc_count = chars.num_tpc_per_gpc * chars.num_gpc,
    .mp_per_tpc = mp_per_tpc_for_chipset(chipset),
    .max_warps_per_mp = max_warps_per_mp_for_sm(sm),
    .cls_copy    = chars.dma_copy_class,
    .cls_eng2d   = chars.twod_class,
    .cls_eng3d   = chars.threed_class,
    .cls_m2mf    = chars.inline_to_memory_class,
    .cls_compute = chars.compute_class,
    .vram_size_B = chars.on_board_video_memory_size,
    .nc_atom_size_B = util_cache_granularity(),
   };

   nouveau_ws_init_shared_mem_sizes(&pdev->base.dev_info);

   /* ZCULL: NVK only uses it with has_zcull_info, which only the nouveau
    * winsys used to set, so ZCULL was off on nvgpu (hidden pixels rejected
    * per pixel instead of per tile).  nvgpu reports the same geometry.
    * The context switch buffer is bound per channel (nvkmd_nvgpu_ctx.c).
    */
   struct nvgpu_gpu_zcull_get_info_args zinfo = { 0 };
   struct nvgpu_gpu_zcull_get_ctx_size_args zsize = { 0 };
   if (debug_get_bool_option("NVK_NVGPU_ZCULL", true) &&
       ioctl(pdev->ctrl_fd, NVGPU_GPU_IOCTL_ZCULL_GET_INFO, &zinfo) == 0 &&
       ioctl(pdev->ctrl_fd, NVGPU_GPU_IOCTL_ZCULL_GET_CTX_SIZE, &zsize) == 0 &&
       zsize.size != 0 && zinfo.aliquot_total != 0) {
      pdev->base.dev_info.zcull_info = (struct nv_zcull_device_info) {
         .width_align_pixels = zinfo.width_align_pixels,
         .height_align_pixels = zinfo.height_align_pixels,
         .pixel_squares_by_aliquots = zinfo.pixel_squares_by_aliquots,
         .aliquot_total = zinfo.aliquot_total,
         .zcull_region_byte_multiplier = zinfo.region_byte_multiplier,
         .zcull_region_header_size = zinfo.region_header_size,
         .zcull_subregion_header_size = zinfo.subregion_header_size,
         .subregion_count = zinfo.subregion_count,
         .subregion_width_align_pixels = zinfo.subregion_width_align_pixels,
         .subregion_height_align_pixels = zinfo.subregion_height_align_pixels,
         .ctxsw_size = zsize.size,
         .ctxsw_align = 4096,
      };
      pdev->base.dev_info.has_zcull_info = true;
   }
   mesa_logi("nvk/nvgpu: zcull %s (ctx %u B, aliquots %u, subregions %u, align %ux%u)",
             pdev->base.dev_info.has_zcull_info ? "on" : "off", zsize.size,
             zinfo.aliquot_total, zinfo.subregion_count,
             zinfo.width_align_pixels, zinfo.height_align_pixels);

   strncpy(pdev->base.dev_info.chipset_name, (const char*)&chars.chipname[0], sizeof(pdev->base.dev_info.chipset_name));


   pdev->base.kmd_info = (struct nvkmd_info) {
      .has_dma_buf = true,
      // .has_get_vram_used = nouveau_ws_device_vram_used(ws_dev) != 0,
      .has_alloc_tiled = true,// nouveau_ws_device_has_tiled_bo(ws_dev),
      .has_map_fixed = true,
      .has_overmap = true,
   };

   // XXX is this correct?
   uint64_t os_page_size;
   os_get_page_size(&os_page_size);
   assert(os_page_size <= UINT32_MAX);
   pdev->base.bind_align_B = os_page_size;

   /* Report the SoC display device's DRM nodes when present (see
    * find_tegra_display_drm_device); NVK still uses render_fd (the tegra
    * host1x node) internally for syncpoints.
    */
   if (!find_tegra_display_drm_device(&pdev->base.drm.primary_dev,
                                      &pdev->base.drm.render_dev)) {
      /* DRM primary is optional */
      if ((drm_device->available_nodes & (1 << DRM_NODE_PRIMARY)) &&
          !stat(drm_device->nodes[DRM_NODE_PRIMARY], &st))
         pdev->base.drm.primary_dev = st.st_rdev;
   }

   pdev->primary_fd = -1;
   pdev->render_fd = open(drm_device->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);

   /* NVIDIA's OOT host1x-fence driver converts between syncpoint thresholds
    * and sync_file fds; needed for VK_*_HANDLE_TYPE_SYNC_FD (WSI implicit
    * sync, Android fences).  Optional.
    */
   pdev->host1x_fence_fd = open("/dev/host1x-fence", O_RDWR | O_CLOEXEC);

   pdev->syncobj_sync_type = nvkmd_nvgpu_sync_get_type(pdev);
   pdev->sync_types[0] = &pdev->syncobj_sync_type;
   pdev->sync_types[1] = NULL;
   pdev->base.sync_types = pdev->sync_types;

   *pdev_out = &pdev->base;

   return VK_SUCCESS;
}

static void
nvkmd_nvgpu_pdev_destroy(struct nvkmd_pdev *_pdev)
{
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(_pdev);

//    if (pdev->primary_fd >= 0)
//       close(pdev->primary_fd);

//    nouveau_ws_device_destroy(pdev->ws_dev);
   FREE(pdev);
}

static uint64_t
nvkmd_nvgpu_pdev_get_vram_used(struct nvkmd_pdev *_pdev)
{
      printf("unimpl: nvkmd_nvgpu_pdev_get_vram_used\n");
      return 0;
}

static int
nvkmd_nvgpu_pdev_get_drm_primary_fd(struct nvkmd_pdev *_pdev)
{
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(_pdev);

   if (pdev->primary_fd >= 0)
      return pdev->primary_fd;

   if (pdev->base.drm.primary_dev == 0)
      return -1;

   drmDevicePtr drm_device = NULL;
   int ret = drmGetDeviceFromDevId(pdev->base.drm.primary_dev, 0, &drm_device);
   if (ret != 0)
      return -1;

   int fd = open(drm_device->nodes[DRM_NODE_PRIMARY], O_RDWR | O_CLOEXEC);
   drmFreeDevice(&drm_device);

   pdev->primary_fd = fd;

   return pdev->primary_fd;
}

const struct nvkmd_pdev_ops nvkmd_nvgpu_pdev_ops = {
   .destroy = nvkmd_nvgpu_pdev_destroy,
   .get_vram_used = nvkmd_nvgpu_pdev_get_vram_used,
   .get_drm_primary_fd = nvkmd_nvgpu_pdev_get_drm_primary_fd,
   .create_dev = nvkmd_nvgpu_create_dev,
};
