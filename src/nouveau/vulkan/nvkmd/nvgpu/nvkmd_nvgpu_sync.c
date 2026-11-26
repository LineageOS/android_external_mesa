#include "nvk_device.h"
#include "nvkmd_nvgpu.h"

#include "vk_log.h"
#include "vk_sync.h"

#include "util/u_debug.h"

#include "drm-uapi/tegra_drm.h"
#include "drm-uapi/host1x-fence.h"
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <vulkan/vulkan_core.h>

static VkResult
nvkmd_nvgpu_sync_get_value(struct vk_device *device,
                         struct vk_sync *sync,
                         uint64_t *value);

static VkResult
nvkmd_nvgpu_sync_init(struct vk_device *device,
                    struct vk_sync *sync,
                    uint64_t initial_value)
{
   struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(sync);

   sobj->local_offset = initial_value;

   return VK_SUCCESS;
}

void
nvkmd_nvgpu_sync_finish(struct vk_device *device,
                      struct vk_sync *sync)
{
}

static VkResult
nvkmd_nvgpu_sync_signal(struct vk_device *device,
                      struct vk_sync *sync,
                      uint64_t value)
{
   struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(sync);
   struct nvk_device *nvk_dev = container_of(device, struct nvk_device, vk);
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(nvk_dev->nvkmd);
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(dev->base.pdev);

   if (!sobj->initialized) {
      return VK_SUCCESS;
   }

   uint64_t cur_value;
   nvkmd_nvgpu_sync_get_value(device, sync, &cur_value);
   assert(cur_value + 1 == value);

   struct drm_tegra_syncpt_incr incr_args = {
      .id = sobj->syncpoint_id,
   };
   if (ioctl(pdev->render_fd, DRM_IOCTL_TEGRA_SYNCPT_INCR, &incr_args) == -1) {
      printf("failed DRM_IOCTL_TEGRA_SYNCPT_INCR: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_sync_get_value(struct vk_device *device,
                         struct vk_sync *sync,
                         uint64_t *value)
{
   struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(sync);
   struct nvk_device *nvk_dev = container_of(device, struct nvk_device, vk);
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(nvk_dev->nvkmd);
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(dev->base.pdev);

   if (!sobj->initialized) {
      *value = 0;
      return VK_SUCCESS; // is this correct?
   }

   struct drm_tegra_syncpt_read read_args = {
      .id = sobj->syncpoint_id,
   };
   if (ioctl(pdev->render_fd, DRM_IOCTL_TEGRA_SYNCPT_READ, &read_args) == -1) {
      printf("failed DRM_IOCTL_TEGRA_SYNCPT_READ: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   *value = read_args.value + sobj->local_offset;

   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_sync_reset(struct vk_device *device,
                     struct vk_sync *sync)
{
   struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(sync);

   sobj->initialized = false;

   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_sync_wait_many(struct vk_device *device,
                         uint32_t wait_count,
                         const struct vk_sync_wait *waits,
                         enum vk_sync_wait_flags wait_flags,
                         uint64_t abs_timeout_ns)
{
   struct nvk_device *nvk_dev = container_of(device, struct nvk_device, vk);
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(nvk_dev->nvkmd);
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(dev->base.pdev);

   // TODO: improve timeout case?

   for (int i = 0; i < wait_count; ++i) {
      struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(waits[i].sync);

      if (!sobj->initialized) {
         continue; // no work is pending on this syncpoint. XXX this is not actually correct; things can trigger sync other than GPU work!
      }

      // if (sobj->base.flags & VK_SYNC_IS_TIMELINE && waits[i].wait_value <= sobj->local_offset) {
      //    continue; // already finished??
      // }

      uint64_t cur_val;
      VkResult res = nvkmd_nvgpu_sync_get_value(device, waits[i].sync, &cur_val);
      if (res != VK_SUCCESS)
         return res;

      /* Compare raw 32-bit syncpoint values, wrap-safe.  Binary syncs are
       * waited with wait_value == 0, so comparing logical values
       * (cur_val >= wait_value) was always true and binary waits (fences,
       * vkQueueWaitIdle) returned before the GPU finished.  The raw target
       * wait_value - local_offset is right for both binary (signal_value 0)
       * and timeline syncs.
       */
      const uint32_t raw_cur = (uint32_t)(cur_val - sobj->local_offset);
      const uint32_t raw_target = (uint32_t)(waits[i].wait_value - sobj->local_offset);
      if ((int32_t)(raw_cur - raw_target) >= 0)
         continue; // already finished

      struct drm_tegra_syncpoint_wait wait_arg = {
         .timeout_ns = abs_timeout_ns,
         .id = sobj->syncpoint_id,
         .threshold = raw_target,
      };
      if (nvgpu_ioctl(pdev->render_fd, DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, &wait_arg) == -1) {
         printf("wait: failed to DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: %d\n", errno);
         return VK_ERROR_UNKNOWN;
      }

      /* Waiting does not consume the payload; only reset() does. */
   }


   return VK_SUCCESS;
}

/* Binary syncs are signalled with value 0, so the raw syncpoint threshold of
 * the current payload is -local_offset (see nvkmd_nvgpu_exec_ctx_signal).
 */
static VkResult
nvkmd_nvgpu_sync_export_sync_file(struct vk_device *device,
                                  struct vk_sync *sync,
                                  int *sync_file)
{
   struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(sync);
   struct nvk_device *nvk_dev = container_of(device, struct nvk_device, vk);
   struct nvkmd_nvgpu_pdev *pdev =
      nvkmd_nvgpu_pdev(nvkmd_nvgpu_dev(nvk_dev->nvkmd)->base.pdev);

   if (!sobj->initialized) {
      /* Nothing pending: -1 is a valid, already-signalled sync file. */
      *sync_file = -1;
      return VK_SUCCESS;
   }

   struct host1x_create_fence args = {
      .id = sobj->syncpoint_id,
      .threshold = (uint32_t)(-sobj->local_offset),
   };
   if (ioctl(pdev->host1x_fence_fd, HOST1X_IOCTL_CREATE_FENCE, &args) == -1)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "HOST1X_IOCTL_CREATE_FENCE(%u, %u) failed: %m",
                       args.id, args.threshold);

   *sync_file = args.fence_fd;
   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_sync_import_sync_file(struct vk_device *device,
                                  struct vk_sync *sync,
                                  int sync_file)
{
   struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(sync);
   struct nvk_device *nvk_dev = container_of(device, struct nvk_device, vk);
   struct nvkmd_nvgpu_pdev *pdev =
      nvkmd_nvgpu_pdev(nvkmd_nvgpu_dev(nvk_dev->nvkmd)->base.pdev);

   if (sync_file < 0) {
      sobj->initialized = false; /* signalled */
      return VK_SUCCESS;
   }

   struct host1x_fence_extract_fence fences[8];
   struct host1x_fence_extract args = {
      .fence_fd = sync_file,
      .num_fences = ARRAY_SIZE(fences),
      .fences_ptr = (uintptr_t)fences,
   };
   if (ioctl(pdev->host1x_fence_fd, HOST1X_IOCTL_FENCE_EXTRACT, &args) == 0 &&
       args.num_fences <= 1) {
      if (args.num_fences == 0) {
         sobj->initialized = false; /* stub / already signalled */
      } else {
         /* One host1x syncpoint threshold: GPU and CPU waits stay native. */
         sobj->initialized = true;
         sobj->syncpoint_id = fences[0].id;
         sobj->local_offset = -(int64_t)fences[0].threshold;
      }
      return VK_SUCCESS;
   }

   /* Not syncpoint-backed (other driver) or several fences: wait on the CPU.
    * Correct but synchronous; good enough until a real case shows up.
    */
   struct pollfd pfd = { .fd = sync_file, .events = POLLIN };
   int ret;
   do {
      ret = poll(&pfd, 1, -1);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
   if (ret != 1)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "waiting on imported sync file failed: %m");

   sobj->initialized = false;
   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_sync_move(struct vk_device *device,
                    struct vk_sync *dst,
                    struct vk_sync *src)
{
   return vk_errorf(device, VK_ERROR_UNKNOWN,
                    "nvkmd_nvgpu_sync_move: not implemented");
}


struct vk_sync_type
nvkmd_nvgpu_sync_get_type(struct nvkmd_nvgpu_pdev *pdev)
{
   struct vk_sync_type type = {
      .size = sizeof(struct nvkmd_nvgpu_sync),
      .features = VK_SYNC_FEATURE_BINARY |
                  VK_SYNC_FEATURE_GPU_WAIT |
                  VK_SYNC_FEATURE_CPU_RESET |
                  VK_SYNC_FEATURE_CPU_SIGNAL |
                  VK_SYNC_FEATURE_WAIT_PENDING |
                  VK_SYNC_FEATURE_CPU_WAIT |
                  VK_SYNC_FEATURE_TIMELINE,
      .init = nvkmd_nvgpu_sync_init,
      .finish = nvkmd_nvgpu_sync_finish,
      .signal = nvkmd_nvgpu_sync_signal,
      .get_value = nvkmd_nvgpu_sync_get_value,
      .reset = nvkmd_nvgpu_sync_reset,
      .move = nvkmd_nvgpu_sync_move,
      .wait_many = nvkmd_nvgpu_sync_wait_many,
      /* No opaque fd support: don't advertise it. */
   };
   /* On by default (Android needs sync_file). NVK_NVGPU_SYNC_FILE=0 turns it
    * off: an earlier, unexplained system hang may have involved it.
    */
   if (pdev->host1x_fence_fd >= 0 &&
       debug_get_bool_option("NVK_NVGPU_SYNC_FILE", true)) {
      type.import_sync_file = nvkmd_nvgpu_sync_import_sync_file;
      type.export_sync_file = nvkmd_nvgpu_sync_export_sync_file;
   }
   return type;
}
