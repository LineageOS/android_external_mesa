/*
 * Copyright © 2024 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */

#include "cla16f.h"
#include "clc56f.h"
#include "nvk_device.h"
#include "nvkmd_nvgpu.h"

#include "nvtypes.h"
#include "vk_log.h"
#include "vk_sync.h"

#include <stdint.h>
#include <string.h>
#include <xf86drm.h>
#include "drm-uapi/tegra_drm.h"
#include "util/u_memory.h"
#include "vulkan/vulkan_core.h"
#include <sys/ioctl.h>

#include "drm-uapi/nvgpu-ctrl.h"
#include "drm-uapi/nvgpu-as.h"
#include "drm-uapi/nvgpu.h"
// #include "drm-uapi/nvmisc.h"
#include "util/u_debug.h"

#define INVAL_PUSH_OFFSET_B 0x800

static VkResult
nvkmd_nvgpu_exec_ctx_flush(struct nvkmd_ctx *_ctx,
                             struct vk_object_base *log_obj);

static VkResult
nvkmd_nvgpu_create_exec_ctx(struct nvkmd_dev *_dev,
                              struct vk_object_base *log_obj,
                              enum nvkmd_engines engines,
                              struct nvkmd_ctx **ctx_out)
{
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(_dev);
   VkResult err;

   struct nvkmd_nvgpu_exec_ctx *ctx = CALLOC_STRUCT(nvkmd_nvgpu_exec_ctx);
   if (ctx == NULL)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   ctx->base.ops = &nvkmd_nvgpu_exec_ctx_ops;
   ctx->base.dev = &dev->base;

   err = nvkmd_dev_alloc_mapped_mem(_dev, log_obj, 0x40000,  0x1000, NVKMD_MEM_GART, NVKMD_MEM_MAP_RDWR,  &ctx->gp_fifo);
   if (err != VK_SUCCESS)
   	return err;

   /* ZCULL context switch buffer, sized as nvgpu asks (ZCULL_GET_CTX_SIZE). */
   const struct nv_device_info *dev_info = &_dev->pdev->dev_info;
   const bool bind_zcull = (engines & NVKMD_ENGINE_3D) && dev_info->has_zcull_info;
   if (bind_zcull) {
      err = nvkmd_dev_alloc_mapped_mem(_dev, log_obj,
                                       align64(dev_info->zcull_info.ctxsw_size, 0x1000),
                                       dev_info->zcull_info.ctxsw_align,
                                       NVKMD_MEM_VRAM, NVKMD_MEM_MAP_RDWR,
                                       &ctx->zcull_buf);
      if (err != VK_SUCCESS)
         return err;
   }

   /* nvgpu's job post-fence is only "WFI + syncpoint increment": unlike the
    * nouveau kernel fence, nothing writes dirty GPU L2 lines back to memory,
    * so CPU readers (and other non-GPU clients) could see stale data after
    * the fence signalled.  Keep a tiny push buffer that we append to every
    * submission that signals: WFI, L2 FLUSH_DIRTY, then a SYS_MEMBAR.
    */
   ctx->l2_inval = debug_get_bool_option("NVK_NVGPU_L2_INVALIDATE", true);
   err = nvkmd_dev_alloc_mapped_mem(_dev, log_obj, 0x1000, 0x1000, NVKMD_MEM_GART, NVKMD_MEM_MAP_RDWR, &ctx->flush_push);
   if (err != VK_SUCCESS)
      return err;
   {
#define HOST_INC(mthd, count) ((1u << 29) | ((uint32_t)(count) << 16) | ((mthd) >> 2))
      uint32_t *p = ctx->flush_push->map;
      uint32_t n = 0;
      p[n++] = HOST_INC(NVC56F_WFI, 1);
      p[n++] = NVC56F_WFI_SCOPE_ALL;
      p[n++] = HOST_INC(NVC56F_MEM_OP_A, 4);
      p[n++] = 0;
      p[n++] = 0;
      p[n++] = 0;
      p[n++] = NVC56F_MEM_OP_D_OPERATION_L2_FLUSH_DIRTY << 27;
      p[n++] = HOST_INC(NVC56F_MEM_OP_A, 4);
      p[n++] = 0;
      p[n++] = 0;
      p[n++] = NVC56F_MEM_OP_C_MEMBAR_TYPE_SYS_MEMBAR;
      p[n++] = NVC56F_MEM_OP_D_OPERATION_MEMBAR << 27;
      ctx->flush_push_size_B = n * 4;

      /* Prelude for every GPFIFO submission (at INVAL_PUSH_OFFSET_B): the
       * GPU L2 caches sysmem and nvgpu never invalidates it, so data the CPU
       * wrote after an earlier GPU read (uniforms, vertex data, descriptors,
       * shaders, "HOST_COHERENT" memory included) would be served stale from
       * L2 indefinitely (scripts/vkl2stale.c).  WFI, write back dirty lines,
       * then drop the clean sysmem lines.
       */
      p = (uint32_t *)((char *)ctx->flush_push->map + INVAL_PUSH_OFFSET_B);
      n = 0;
      p[n++] = HOST_INC(NVC56F_WFI, 1);
      p[n++] = NVC56F_WFI_SCOPE_ALL;
      p[n++] = HOST_INC(NVC56F_MEM_OP_A, 4);
      p[n++] = 0;
      p[n++] = 0;
      p[n++] = 0;
      p[n++] = NVC56F_MEM_OP_D_OPERATION_L2_FLUSH_DIRTY << 27;
      p[n++] = HOST_INC(NVC56F_MEM_OP_A, 4);
      p[n++] = 0;
      p[n++] = 0;
      p[n++] = 0;
      p[n++] = NVC56F_MEM_OP_D_OPERATION_L2_SYSMEM_INVALIDATE << 27;
      ctx->inval_push_size_B = n * 4;
#undef HOST_INC
   }

   struct nvgpu_gpu_open_channel_args open_args = {
      .in.runlist_id = 0 // what nvidia passes
   };
   if (ioctl(dev->ctrl_fd, NVGPU_GPU_IOCTL_OPEN_CHANNEL, &open_args) == -1) {
      printf("failed to NVGPU_GPU_IOCTL_OPEN_CHANNEL: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }
   ctx->channel_fd = open_args.out.channel_fd;

   struct nvgpu_gpu_open_tsg_args open_tsg_args = {
      .flags = 0,
   };
   if (ioctl(dev->ctrl_fd, NVGPU_GPU_IOCTL_OPEN_TSG, &open_tsg_args) == -1) {
      printf("failed to NVGPU_GPU_IOCTL_OPEN_TSG: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }
   ctx->tsg_fd = open_tsg_args.tsg_fd;

   struct nvgpu_tsg_create_subcontext_args create_subcontext_args = {
      .type = NVGPU_TSG_SUBCONTEXT_TYPE_SYNC,
      .as_fd = dev->heap_as_fd,
   };
   if (ioctl(ctx->tsg_fd, NVGPU_TSG_IOCTL_CREATE_SUBCONTEXT, &create_subcontext_args) == -1) {
      printf("failed to NVGPU_TSG_IOCTL_CREATE_SUBCONTEXT: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }
   ctx->veid = create_subcontext_args.veid;

   struct nvgpu_as_bind_channel_args bind_channel_args = {
      .channel_fd = ctx->channel_fd
   };
   if (ioctl(dev->heap_as_fd, NVGPU_AS_IOCTL_BIND_CHANNEL, &bind_channel_args) == -1) {
      printf("failed to NVGPU_AS_IOCTL_BIND_CHANNEL: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   struct nvgpu_tsg_bind_channel_ex_args tsg_bind_channel_args = {
      .channel_fd = ctx->channel_fd,
      .subcontext_id = ctx->veid,
   };
   if (ioctl(ctx->tsg_fd, NVGPU_TSG_IOCTL_BIND_CHANNEL_EX, &tsg_bind_channel_args) == -1) {
      printf("failed to NVGPU_TSG_IOCTL_BIND_CHANNEL_EX: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   // TODO: move to SETUP_BIND, this syscall is deprecated
   struct nvgpu_alloc_gpfifo_ex_args alloc_gpfifo_args = {
      .num_entries = NVGPU_GPFIFO_SIZE,
      .num_inflight_jobs = 0x100, // what nvidia passes
   };
   if (ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_ALLOC_GPFIFO_EX, &alloc_gpfifo_args) == -1) {
      printf("failed to NVGPU_IOCTL_CHANNEL_ALLOC_GPFIFO_EX: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   // unclear to me what exactly this does
   struct nvgpu_alloc_obj_ctx_args alloc_obj_ctx_args = {
      .flags = 0, // NVGPU_ALLOC_OBJ_FLAGS_*
   };

   if (engines & NVKMD_ENGINE_COPY) {
      alloc_obj_ctx_args.class_num = dev->base.pdev->dev_info.cls_copy;
      if (ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX, &alloc_obj_ctx_args) == -1) {
         printf("failed to NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX: %d\n", errno);
         return VK_ERROR_UNKNOWN;
      }
      ctx->copy_object_id = alloc_obj_ctx_args.obj_id;
   }
   if (engines & NVKMD_ENGINE_2D) {
      alloc_obj_ctx_args.class_num = dev->base.pdev->dev_info.cls_eng2d;
      if (ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX, &alloc_obj_ctx_args) == -1) {
         printf("failed to NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX: %d\n", errno);
         return VK_ERROR_UNKNOWN;
      }
      ctx->twoD_object_id = alloc_obj_ctx_args.obj_id;
   }
   if (engines & NVKMD_ENGINE_3D) {
      alloc_obj_ctx_args.class_num = dev->base.pdev->dev_info.cls_eng3d;
      if (ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX, &alloc_obj_ctx_args) == -1) {
         printf("failed to NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX: %d\n", errno);
         return VK_ERROR_UNKNOWN;
      }
      ctx->threeD_object_id = alloc_obj_ctx_args.obj_id;
   }
   if (engines & NVKMD_ENGINE_M2MF) {
      alloc_obj_ctx_args.class_num = dev->base.pdev->dev_info.cls_m2mf;
      if (ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX, &alloc_obj_ctx_args) == -1) {
         printf("failed to NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX: %d\n", errno);
         return VK_ERROR_UNKNOWN;
      }
      ctx->m2mf_object_id = alloc_obj_ctx_args.obj_id;
   }
   if (engines & NVKMD_ENGINE_COMPUTE) {
      alloc_obj_ctx_args.class_num = dev->base.pdev->dev_info.cls_compute;
      if (ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX, &alloc_obj_ctx_args) == -1) {
         printf("failed to NVGPU_IOCTL_CHANNEL_ALLOC_OBJ_CTX: %d\n", errno);
         return VK_ERROR_UNKNOWN;
      }
      ctx->compute_object_id = alloc_obj_ctx_args.obj_id;
   }

   // TODO:
   // struct nvgpu_set_error_notifier set_error_notifier_args = {
   //    // .
   // };

   /* This used to pass the mode constant (2) as the ioctl request: the call
    * "succeeded" without reaching nvgpu, so no ZCULL buffer was ever bound.
    */
   if (bind_zcull) {
      struct nvgpu_zcull_bind_args zcull_bind_args = {
         .gpu_va = ctx->zcull_buf->va->addr,
         .mode = NVGPU_ZCULL_MODE_SEPARATE_BUFFER,
      };
      if (ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_ZCULL_BIND, &zcull_bind_args) == -1) {
         printf("failed to NVGPU_IOCTL_CHANNEL_ZCULL_BIND: %d\n", errno);
         return VK_ERROR_UNKNOWN;
      }
   }

   // struct nvgpu_as_bind_channel_args bind_args;

   // ctx->ws_dev = dev->ws_dev;

   // STATIC_ASSERT(NVKMD_ENGINE_COPY     == (int)nvgpu_WS_ENGINE_COPY);
   // STATIC_ASSERT(NVKMD_ENGINE_2D       == (int)nvgpu_WS_ENGINE_2D);
   // STATIC_ASSERT(NVKMD_ENGINE_3D       == (int)nvgpu_WS_ENGINE_3D);
   // STATIC_ASSERT(NVKMD_ENGINE_M2MF     == (int)nvgpu_WS_ENGINE_M2MF);
   // STATIC_ASSERT(NVKMD_ENGINE_COMPUTE  == (int)nvgpu_WS_ENGINE_COMPUTE);

   // err = nvgpu_ws_context_create(dev->ws_dev, (int)engines, &ctx->ws_ctx);
   // if (err != 0) {
   //    FREE(ctx);
   //    if (err == -ENOSPC)
   //       return vk_error(log_obj, VK_ERROR_TOO_MANY_OBJECTS);
   //    else
   //       return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
   // }

   // err = drmSyncobjCreate(dev->ws_dev->fd, 0, &ctx->syncobj);
   // if (err < 0) {
   //    nvgpu_ws_context_destroy(ctx->ws_ctx);
   //    FREE(ctx);
   //    return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   // }

   // ctx->max_push = MIN2(NVKMD_nvgpu_MAX_PUSH, dev->ws_dev->max_push);

   // ctx->req = (struct drm_nvgpu_exec) {
   //    .channel = ctx->ws_ctx->channel,
   //    .push_count = 0,
   //    .wait_count = 0,
   //    .sig_count = 0,
   //    .push_ptr = (uintptr_t)&ctx->req_push,
   //    .wait_ptr = (uintptr_t)&ctx->req_wait,
   //    .sig_ptr = (uintptr_t)&ctx->req_sig,
   // };

   *ctx_out = &ctx->base;

   return VK_SUCCESS;
}

static void
nvkmd_nvgpu_exec_ctx_destroy(struct nvkmd_ctx *_ctx)
{
   // struct nvkmd_nvgpu_exec_ctx *ctx = nvkmd_nvgpu_exec_ctx(_ctx);

   // ASSERTED int err = drmSyncobjDestroy(ctx->ws_dev->fd, ctx->syncobj);
   // assert(err == 0);

   // nvgpu_ws_context_destroy(ctx->ws_ctx);
   // FREE(ctx);

   printf("unimpl: nvkmd_nvgpu_exec_ctx_destroy\n");
}

static VkResult
nvkmd_nvgpu_exec_ctx_wait(struct nvkmd_ctx *_ctx,
                            struct vk_object_base *log_obj,
                            uint32_t wait_count,
                            const struct vk_sync_wait *waits)
{
   struct nvkmd_nvgpu_exec_ctx *ctx = nvkmd_nvgpu_exec_ctx(_ctx);


   for (uint32_t i = 0; i < wait_count; i++) {
      struct nvkmd_nvgpu_sync *sync = vk_sync_as_nvgpu_sync(waits[i].sync);
      assert(sync != NULL);

      /* Never submitted to a syncpoint (e.g. CPU-signalled): nothing to
       * wait for on the GPU.
       */
      if (!sync->initialized)
         continue;

      if (ctx->is_fence_filled) {
         VkResult res = nvkmd_nvgpu_exec_ctx_flush(_ctx, log_obj);
         if (res != VK_SUCCESS) { return res; }
      }
      assert(!ctx->is_fence_filled);
      ctx->is_fence_filled = true;

      /* The fence takes a raw syncpoint threshold; the logical value is
       * offset by local_offset (binary syncs wait with wait_value 0).
       */
      ctx->fence = (struct nvgpu_fence) {
         .id = sync->syncpoint_id,
         .value = (uint32_t)(waits[i].wait_value - sync->local_offset),
      };

      // VkResult result = nvkmd_nvgpu_ctx_add_sync(&ctx->base, log_obj,
      //                                              &ctx->req.wait_count,
      //                                              ctx->req_wait,
      //                                              waits[i].sync,
      //                                              waits[i].wait_value);

         // nvgpu_syncs[(*nvgpu_sync_count)++] = (struct drm_nvgpu_sync) {
      //    .flags = sync_value ? DRM_nvgpu_SYNC_TIMELINE_SYNCOBJ :
      //                          DRM_nvgpu_SYNC_SYNCOBJ,
      //    .handle = syncobj->syncobj,
      //    .timeline_value = sync_value,
   // }


      // if (result != VK_SUCCESS)
      //    return result;
   }

   return VK_SUCCESS;

   // printf("unimpl: nvkmd_nvgpu_exec_ctx_wait\n");
   // sleep(1);
   // return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_exec_ctx_flush_impl(struct nvkmd_ctx *_ctx,
                             struct vk_object_base *log_obj,
                             struct nvgpu_fence *fence_out
                           )
{
   struct nvkmd_nvgpu_exec_ctx *ctx = nvkmd_nvgpu_exec_ctx(_ctx);
   
   // if (ctx->req.push_count == 0 &&
   //     ctx->req.wait_count == 0 &&
   //     ctx->req.sig_count == 0)
   //    return VK_SUCCESS;

   // int err = drmCommandWriteRead(ctx->ws_dev->fd, DRM_nvgpu_EXEC,
   //                               &ctx->req, sizeof(ctx->req));
   // if (err) {
   //    VkResult result = VK_ERROR_UNKNOWN;
   //    if (err == -ENODEV)
   //       result = VK_ERROR_DEVICE_LOST;
   //    return vk_errorf(log_obj, result, "DRM_nvgpu_EXEC failed: %m");
   // }

   // ctx->req.push_count = 0;
   // ctx->req.wait_count = 0;
   // ctx->req.sig_count = 0;

   // return VK_SUCCESS;

   __u32 flags = NVGPU_SUBMIT_GPFIFO_FLAGS_HW_FORMAT; // nvidia sets HW_FORMAT, not exactly sure what it does;
   if (ctx->is_fence_filled) {
      flags |= NVGPU_SUBMIT_GPFIFO_FLAGS_FENCE_WAIT;
   }
   if (fence_out != NULL) {
      flags |= NVGPU_SUBMIT_GPFIFO_FLAGS_FENCE_GET;
   }

   struct nvgpu_submit_gpfifo_args submit_args = {
      .gpfifo = (__u64)ctx->gp_fifo->map,
      .num_entries = ctx->push_count,
      .flags = flags,
      .fence = ctx->fence,
   };
   if (nvgpu_ioctl(ctx->channel_fd, NVGPU_IOCTL_CHANNEL_SUBMIT_GPFIFO, &submit_args) == -1) {
      printf("failed to NVGPU_IOCTL_CHANNEL_SUBMIT_GPFIFO %d (%s)\n", errno, strerror(errno));
      return VK_ERROR_UNKNOWN;
   }
   ctx->push_count = 0; 
   ctx->is_fence_filled = false;

   if (fence_out != NULL) {
      *fence_out = submit_args.fence;
   }

   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_exec_ctx_flush(struct nvkmd_ctx *_ctx,
                             struct vk_object_base *log_obj)
{
   return  nvkmd_nvgpu_exec_ctx_flush_impl(_ctx, log_obj, NULL);
}

static VkResult
nvkmd_nvgpu_exec_ctx_exec_raw(struct nvkmd_ctx *_ctx,
                              struct vk_object_base *log_obj,
                              uint32_t exec_count,
                              const struct nvkmd_ctx_exec *execs)
{
   struct nvkmd_nvgpu_exec_ctx *ctx = nvkmd_nvgpu_exec_ctx(_ctx);

   for (uint32_t i = 0; i < exec_count; i++) {
      if (unlikely(ctx->push_count >= NVGPU_GPFIFO_SIZE)) {
         VkResult result = nvkmd_nvgpu_exec_ctx_flush(&ctx->base, log_obj);
         if (result != VK_SUCCESS)
            return result;
      }

      /* This is the hardware limit on all current GPUs */
      assert((execs[i].addr % 4) == 0 && (execs[i].size_B % 4) == 0);
      assert(execs[i].size_B < (1u << 23));

      // insert into gpfifo
      struct nvgpu_gpfifo *fifo_ptr = (struct nvgpu_gpfifo*)ctx->gp_fifo->map;

      #define DRF_ISBIT(bitval,drf)                \
        ( /* coverity[identical_branches] */ \
          (bitval != 0) ? drf )
      #define DRF_SHIFT(drf)          ((DRF_ISBIT(0,drf)) % 32)
      #define DRF_NUM(d,r,f,n)        ((((NvU32)(n))&DRF_MASK(NV ## d ## r ## f))<<DRF_SHIFT(NV ## d ## r ## f))
      #define DRF_MASK(drf)           (0xFFFFFFFFU>>(31-((DRF_ISBIT(1,drf)) % 32)+((DRF_ISBIT(0,drf)) % 32)))

      fifo_ptr[ctx->push_count].entry0 = DRF_NUM(A16F, _GP_ENTRY0, _GET, (execs[i].addr & 0xffffffff) >> 2);
      fifo_ptr[ctx->push_count].entry1 =
         DRF_NUM(A16F, _GP_ENTRY1, _GET_HI, ((execs[i].addr >> 32) & 0xffffffff)) |
         DRF_NUM(A16F, _GP_ENTRY1, _LENGTH, (execs[i].size_B >> 2)) |
         DRF_NUM(A16F, _GP_ENTRY1, _SYNC, (execs[i].no_prefetch ? NVA16F_GP_ENTRY1_SYNC_WAIT : NVA16F_GP_ENTRY1_SYNC_PROCEED));

      ctx->push_count = (ctx->push_count + 1) % NVGPU_GPFIFO_SIZE;
   }

   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_exec_ctx_exec(struct nvkmd_ctx *_ctx,
                          struct vk_object_base *log_obj,
                          uint32_t exec_count,
                          const struct nvkmd_ctx_exec *execs)
{
   struct nvkmd_nvgpu_exec_ctx *ctx = nvkmd_nvgpu_exec_ctx(_ctx);

   /* First entry of a new GPFIFO submission: invalidate GPU L2 sysmem lines. */
   if (ctx->push_count == 0 && exec_count > 0 && ctx->l2_inval) {
      const struct nvkmd_ctx_exec inval = {
         .addr = ctx->flush_push->va->addr + INVAL_PUSH_OFFSET_B,
         .size_B = ctx->inval_push_size_B,
      };
      VkResult result = nvkmd_nvgpu_exec_ctx_exec_raw(_ctx, log_obj, 1, &inval);
      if (result != VK_SUCCESS)
         return result;
   }
   return nvkmd_nvgpu_exec_ctx_exec_raw(_ctx, log_obj, exec_count, execs);
}

static VkResult
nvkmd_nvgpu_exec_ctx_push_flush(struct nvkmd_nvgpu_exec_ctx *ctx,
                                struct vk_object_base *log_obj)
{
   const struct nvkmd_ctx_exec flush = {
      .addr = ctx->flush_push->va->addr,
      .size_B = ctx->flush_push_size_B,
   };
   return nvkmd_nvgpu_exec_ctx_exec(&ctx->base, log_obj, 1, &flush);
}

static VkResult
nvkmd_nvgpu_exec_ctx_signal(struct nvkmd_ctx *_ctx,
                              struct vk_object_base *log_obj,
                              uint32_t signal_count,
                              const struct vk_sync_signal *signals)
{
   struct nvkmd_nvgpu_exec_ctx *ctx = nvkmd_nvgpu_exec_ctx(_ctx);

   struct nvgpu_fence fence;
   if (signal_count != 0) {
      VkResult res = nvkmd_nvgpu_exec_ctx_push_flush(ctx, log_obj);
      if (res != VK_SUCCESS)
         return res;
   }
   VkResult res = nvkmd_nvgpu_exec_ctx_flush_impl(&ctx->base, log_obj, signal_count == 0 ? NULL : &fence);
   if (res != VK_SUCCESS) { return res; }

   if (signal_count != 0) {
      for (uint32_t i = 0; i < signal_count; i++) {
         struct nvkmd_nvgpu_sync *sobj = vk_sync_as_nvgpu_sync(signals[i].sync);
         // assert(!sobj->initialized); this seems to get hit, not sure if OK

         // if (sobj->base.flags & VK_SYNC_IS_TIMELINE) {
         // printf("(vk=%p nv=%d tl=%d) submitted--nv.value=%d vk.value=%lu\n", signals[i].sync, fence.id, sobj->base.flags & VK_SYNC_IS_TIMELINE, fence.value, signals[i].signal_value);
            sobj->local_offset = signals[i].signal_value - fence.value ; // maybe??
         // }

         sobj->initialized = true;
         sobj->syncpoint_id = fence.id;
         // signals[i].signal_value = fence.value;
      }
   }

   return VK_SUCCESS;
}

static VkResult
nvkmd_nvgpu_exec_ctx_sync(struct nvkmd_ctx *_ctx,
                            struct vk_object_base *log_obj)
{
   struct nvkmd_nvgpu_exec_ctx *ctx = nvkmd_nvgpu_exec_ctx(_ctx);
   struct nvkmd_nvgpu_pdev *pdev = nvkmd_nvgpu_pdev(_ctx->dev->pdev);

   struct nvgpu_fence fence;
   VkResult res = nvkmd_nvgpu_exec_ctx_push_flush(ctx, log_obj);
   if (res != VK_SUCCESS)
      return res;
   res = nvkmd_nvgpu_exec_ctx_flush_impl(&ctx->base, log_obj, &fence);
   if (res != VK_SUCCESS) { return res; }

   struct drm_tegra_syncpoint_wait wait_arg = {
      .timeout_ns = -1,
      .id = fence.id,
      .threshold = fence.value, // +1?
   };
   if (nvgpu_ioctl(pdev->render_fd, DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, &wait_arg) == -1) {
      printf("sync: failed to DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: %d\n", errno);
      return VK_ERROR_UNKNOWN;
   }

   return VK_SUCCESS;

   // if (unlikely(ctx->req.sig_count >= NVKMD_nvgpu_MAX_SYNCS)) {
   //    result = nvkmd_nvgpu_exec_ctx_flush(&ctx->base, log_obj);
   //    if (result != VK_SUCCESS)
   //       return result;
   // }

   // ctx->req_sig[ctx->req.sig_count++] = (struct drm_nvgpu_sync) {
   //    .flags = DRM_nvgpu_SYNC_SYNCOBJ,
   //    .handle = ctx->syncobj,
   // };

   // result = nvkmd_nvgpu_exec_ctx_flush(&ctx->base, log_obj);
   // if (result != VK_SUCCESS)
   //    return result;

   // int err = drmSyncobjWait(ctx->ws_dev->fd,
   //                          &ctx->syncobj, 1, INT64_MAX,
   //                          DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
   //                          NULL);
   // if (err) {
   //    return vk_errorf(log_obj, VK_ERROR_UNKNOWN,
   //                     "DRM_SYNCOBJ_WAIT failed: %m");
   // }

   // /* Push an empty again, just to check for errors */
   // struct drm_nvgpu_exec empty = {
   //    .channel = ctx->req.channel,
   // };
   // err = drmCommandWriteRead(ctx->ws_dev->fd, DRM_nvgpu_EXEC,
   //                           &empty, sizeof(empty));
   // if (err) {
   //    return vk_errorf(log_obj, VK_ERROR_DEVICE_LOST,
   //                     "DRM_nvgpu_EXEC failed: %m");
   // }

   // return VK_SUCCESS;

   printf("unimpl: nvkmd_nvgpu_exec_ctx_sync\n");
   return VK_SUCCESS;
}

const struct nvkmd_ctx_ops nvkmd_nvgpu_exec_ctx_ops = {
   .destroy = nvkmd_nvgpu_exec_ctx_destroy,
   .wait = nvkmd_nvgpu_exec_ctx_wait,
   .exec = nvkmd_nvgpu_exec_ctx_exec,
   .signal = nvkmd_nvgpu_exec_ctx_signal,
   .flush = nvkmd_nvgpu_exec_ctx_flush,
   .sync = nvkmd_nvgpu_exec_ctx_sync,
};

static VkResult
nvkmd_nvgpu_create_bind_ctx(struct nvkmd_dev *_dev,
                              struct vk_object_base *log_obj,
                              struct nvkmd_ctx **ctx_out)
{
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(_dev);

   struct nvkmd_nvgpu_bind_ctx *ctx = CALLOC_STRUCT(nvkmd_nvgpu_bind_ctx);
   if (ctx == NULL)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   ctx->base.ops = &nvkmd_nvgpu_bind_ctx_ops;
   ctx->base.dev = &dev->base;

   // ctx->req = (struct drm_nvgpu_vm_bind) {
   //    .flags = DRM_nvgpu_VM_BIND_RUN_ASYNC,
   //    .op_count = 0,
   //    .op_ptr = (uintptr_t)&ctx->req_ops,
   //    .wait_count = 0,
   //    .sig_count = 0,
   //    .wait_ptr = (uintptr_t)&ctx->req_wait,
   //    .sig_ptr = (uintptr_t)&ctx->req_sig,
   // };

   *ctx_out = &ctx->base;

   return VK_SUCCESS;
}

static void
nvkmd_nvgpu_bind_ctx_destroy(struct nvkmd_ctx *_ctx)
{
   struct nvkmd_nvgpu_bind_ctx *ctx = nvkmd_nvgpu_bind_ctx(_ctx);

   FREE(ctx);
}

static VkResult
nvkmd_nvgpu_bind_ctx_wait(struct nvkmd_ctx *_ctx,
                            struct vk_object_base *log_obj,
                            uint32_t wait_count,
                            const struct vk_sync_wait *waits)
{
   // struct nvkmd_nvgpu_bind_ctx *ctx = nvkmd_nvgpu_bind_ctx(_ctx);

   // for (uint32_t i = 0; i < wait_count; i++) {
   //    VkResult result = nvkmd_nvgpu_ctx_add_sync(&ctx->base, log_obj,
   //                                                 &ctx->req.wait_count,
   //                                                 ctx->req_wait,
   //                                                 waits[i].sync,
   //                                                 waits[i].wait_value);
   //    if (result != VK_SUCCESS)
   //       return result;
   // }

   // return VK_SUCCESS;

   printf("unimpl: nvkmd_nvgpu_bind_ctx_wait\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VkResult
nvkmd_nvgpu_bind_ctx_flush(struct nvkmd_ctx *_ctx,
                             struct vk_object_base *log_obj)
{
   // struct nvkmd_nvgpu_bind_ctx *ctx = nvkmd_nvgpu_bind_ctx(_ctx);

   // if (ctx->req.op_count == 0 &&
   //     ctx->req.wait_count == 0 &&
   //     ctx->req.sig_count == 0)
   //    return VK_SUCCESS;

   // int err = drmCommandWriteRead(ctx->ws_dev->fd, DRM_nvgpu_VM_BIND,
   //                               &ctx->req, sizeof(ctx->req));
   // if (err) {
   //    return vk_errorf(log_obj, VK_ERROR_UNKNOWN,
   //                     "DRM_nvgpu_VM_BIND failed: %m");
   // }

   // ctx->req.op_count = 0;
   // ctx->req.wait_count = 0;
   // ctx->req.sig_count = 0;

   // return VK_SUCCESS;

   printf("unimpl: nvkmd_nvgpu_bind_ctx_flush\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VkResult
nvkmd_nvgpu_bind_ctx_bind(struct nvkmd_ctx *_ctx,
                            struct vk_object_base *log_obj,
                            uint32_t bind_count,
                            const struct nvkmd_ctx_bind *binds)
{
   // struct nvkmd_nvgpu_bind_ctx *ctx = nvkmd_nvgpu_bind_ctx(_ctx);

   // for (uint32_t i = 0; i < bind_count; i++) {
   //    STATIC_ASSERT(NVKMD_BIND_OP_BIND   == DRM_nvgpu_VM_BIND_OP_MAP);
   //    STATIC_ASSERT(NVKMD_BIND_OP_UNBIND == DRM_nvgpu_VM_BIND_OP_UNMAP);

   //    struct drm_nvgpu_vm_bind_op op = {
   //       .op = binds[i].op,
   //       .addr = binds[i].va->addr + binds[i].va_offset_B,
   //       .range = binds[i].range_B,
   //       .flags = binds[i].va->pte_kind,
   //    };

   //    if (binds[i].op == NVKMD_BIND_OP_BIND) {
   //       op.handle = nvkmd_nvgpu_mem(binds[i].mem)->bo->handle;
   //       op.bo_offset = binds[i].mem_offset_B;
   //    }

   //    if (ctx->req.op_count > 0) {
   //       struct drm_nvgpu_vm_bind_op *prev_op =
   //          &ctx->req_ops[ctx->req.op_count - 1];

   //       /* Try to coalesce bind ops together if we can */
   //       if (op.op == prev_op->op &&
   //           op.flags == prev_op->flags &&
   //           op.handle == prev_op->handle &&
   //           op.addr == prev_op->addr + prev_op->range &&
   //           op.bo_offset == prev_op->bo_offset + prev_op->range) {
   //          prev_op->range += op.range;
   //          continue;
   //       }
   //    }

   //    if (unlikely(ctx->req.op_count >= NVKMD_nvgpu_MAX_BINDS)) {
   //       VkResult result = nvkmd_nvgpu_bind_ctx_flush(&ctx->base, log_obj);
   //       if (result != VK_SUCCESS)
   //          return result;
   //    }

   //    ctx->req_ops[ctx->req.op_count++] = op;
   // }

   // return VK_SUCCESS;

   printf("unimpl: nvkmd_nvgpu_bind_ctx_bind\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VkResult
nvkmd_nvgpu_bind_ctx_signal(struct nvkmd_ctx *_ctx,
                              struct vk_object_base *log_obj,
                              uint32_t signal_count,
                              const struct vk_sync_signal *signals)
{
   // struct nvkmd_nvgpu_bind_ctx *ctx = nvkmd_nvgpu_bind_ctx(_ctx);

   // for (uint32_t i = 0; i < signal_count; i++) {
   //    VkResult result = nvkmd_nvgpu_ctx_add_sync(&ctx->base, log_obj,
   //                                                 &ctx->req.sig_count,
   //                                                 ctx->req_sig,
   //                                                 signals[i].sync,
   //                                                 signals[i].signal_value);
   //    if (result != VK_SUCCESS)
   //       return result;
   // }

   // return nvkmd_nvgpu_bind_ctx_flush(&ctx->base, log_obj);

   printf("unimpl: nvkmd_nvgpu_bind_ctx_signal\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

const struct nvkmd_ctx_ops nvkmd_nvgpu_bind_ctx_ops = {
   .destroy = nvkmd_nvgpu_bind_ctx_destroy,
   .wait = nvkmd_nvgpu_bind_ctx_wait,
   .bind = nvkmd_nvgpu_bind_ctx_bind,
   .signal = nvkmd_nvgpu_bind_ctx_signal,
   .flush = nvkmd_nvgpu_bind_ctx_flush,
};

VkResult
nvkmd_nvgpu_create_ctx(struct nvkmd_dev *dev,
                         struct vk_object_base *log_obj,
                         enum nvkmd_engines engines,
                         struct nvkmd_ctx **ctx_out)
{
   if (engines == NVKMD_ENGINE_BIND) {
      return nvkmd_nvgpu_create_bind_ctx(dev, log_obj, ctx_out);
   } else {
      assert(!(engines & NVKMD_ENGINE_BIND));
      return nvkmd_nvgpu_create_exec_ctx(dev, log_obj, engines, ctx_out);
   }
}
