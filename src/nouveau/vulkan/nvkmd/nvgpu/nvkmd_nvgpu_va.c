/*
 * Copyright © 2024 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */

#include "nvkmd_nvgpu.h"

#include "nouveau_bo.h"
#include "util/bitscan.h"
#include "vk_log.h"

#include <inttypes.h>
#include <stdio.h>
#include <xf86drm.h>

// static VkResult MUST_CHECK
// alloc_heap_addr_locked(struct nvkmd_nvgpu_dev *dev,
//                        struct vk_object_base *log_obj,
//                        enum nvkmd_va_flags flags,
//                        uint64_t size_B, uint64_t align_B,
//                        uint64_t fixed_addr, uint64_t *addr_out)
// {
//    if (flags & NVKMD_VA_ALLOC_FIXED) {
//       assert(flags & NVKMD_VA_REPLAY);
//       if (fixed_addr < NVKMD_nvgpu_REPLAY_HEAP_START ||
//           fixed_addr >= NVKMD_nvgpu_REPLAY_HEAP_END) {
//          return vk_errorf(log_obj, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
//                           "Capture address 0x%" PRIx64 " not in the reaplay "
//                           "heap address range [0x%" PRIx64 ", 0x%" PRIx64 ")",
//                           fixed_addr, NVKMD_nvgpu_REPLAY_HEAP_START,
//                           NVKMD_nvgpu_REPLAY_HEAP_END);
//       }

//       if (fixed_addr & (align_B - 1)) {
//          return vk_errorf(log_obj, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
//                           "Unaligned capture address: 0x%" PRIx64, fixed_addr);
//       }

//       if (!util_vma_heap_alloc_addr(&dev->replay_heap, fixed_addr, size_B)) {
//          return vk_errorf(log_obj, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
//                           "Replay address collision: 0x%" PRIx64, fixed_addr);
//       }

//       *addr_out = fixed_addr;
//    } else if (flags & NVKMD_VA_REPLAY) {
//       *addr_out = util_vma_heap_alloc(&dev->replay_heap, size_B, align_B);
//       if (*addr_out == 0)
//          return vk_errorf(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY,
//                           "Failed to allocate virtual address range");
//    } else {
//       *addr_out = util_vma_heap_alloc(&dev->heap, size_B, align_B);
//       if (*addr_out == 0)
//          return vk_errorf(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY,
//                           "Failed to allocate virtual address range");
//    }

//    return VK_SUCCESS;
// }

// static VkResult MUST_CHECK
// alloc_heap_addr(struct nvkmd_nvgpu_dev *dev,
//                 struct vk_object_base *log_obj,
//                 enum nvkmd_va_flags flags,
//                 uint64_t size_B, uint64_t align_B,
//                 uint64_t fixed_addr, uint64_t *addr_out)
// {
//    simple_mtx_lock(&dev->heap_mutex);
//    VkResult result = alloc_heap_addr_locked(dev, log_obj, flags,
//                                             size_B, align_B,
//                                             fixed_addr, addr_out);
//    simple_mtx_unlock(&dev->heap_mutex);
//    return result;
// }

// static void
// free_heap_addr(struct nvkmd_nvgpu_dev *dev,
//                enum nvkmd_va_flags flags,
//                uint64_t addr, uint64_t size_B)
// {
//    simple_mtx_lock(&dev->heap_mutex);
//    if (flags & NVKMD_VA_REPLAY) {
//       assert(addr >= NVKMD_nvgpu_REPLAY_HEAP_START);
//       assert(addr <= NVKMD_nvgpu_REPLAY_HEAP_END);
//       assert(addr + size_B <= NVKMD_nvgpu_REPLAY_HEAP_END);

//       util_vma_heap_free(&dev->replay_heap, addr, size_B);
//    } else {
//       assert(addr >= NVKMD_nvgpu_HEAP_START);
//       assert(addr <= NVKMD_nvgpu_HEAP_END);
//       assert(addr + size_B <= NVKMD_nvgpu_HEAP_END);

//       util_vma_heap_free(&dev->heap, addr, size_B);
//    }
//    simple_mtx_unlock(&dev->heap_mutex);
// }

static VkResult MUST_CHECK
vm_bind(struct nvkmd_nvgpu_dev *dev,
        struct vk_object_base *log_obj,
        struct drm_nvgpu_vm_bind_op *op)
{
   // struct drm_nvgpu_vm_bind vmbind = {
   //    .op_count = 1,
   //    .op_ptr = (uint64_t)(uintptr_t)(void *)op,
   // };
   // int err = drmCommandWriteRead(dev->ws_dev->fd, DRM_nvgpu_VM_BIND,
   //                               &vmbind, sizeof(vmbind));
   // if (err)
   //    return vk_errorf(log_obj, VK_ERROR_UNKNOWN, "vm_bind failed: %m");

   // return VK_SUCCESS;

   printf("unimpl: vm_bind\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

VkResult
nvkmd_nvgpu_alloc_va(struct nvkmd_dev *_dev,
                       struct vk_object_base *log_obj,
                       enum nvkmd_va_flags flags, uint8_t pte_kind,
                       uint64_t size_B, uint64_t align_B,
                       uint64_t fixed_addr, struct nvkmd_va **va_out)
{
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(_dev);
   // VkResult result;

   printf("unimpl: nvkmd_nvgpu_alloc_va\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;

   // struct nvkmd_nvgpu_va *va = CALLOC_STRUCT(nvkmd_nvgpu_va);
   // if (va == NULL)
   //    return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);

   // const uint32_t min_align_B = _dev->pdev->bind_align_B;
   // size_B = align64(size_B, min_align_B);

   // assert(util_is_power_of_two_or_zero64(align_B));
   // align_B = MAX2(align_B, min_align_B);

   // assert((fixed_addr == 0) == !(flags & NVKMD_VA_ALLOC_FIXED));

   // result = alloc_heap_addr(dev, log_obj, flags, size_B, align_B,
   //                          fixed_addr, &va->base.addr);
   // if (result != VK_SUCCESS)
   //    goto fail_alloc;

   // if (flags & NVKMD_VA_SPARSE) {
   //    struct drm_nvgpu_vm_bind_op bind = {
   //       .op = DRM_nvgpu_VM_BIND_OP_MAP,
   //       .addr = va->base.addr,
   //       .range = size_B,
   //       .flags = DRM_nvgpu_VM_BIND_SPARSE,
   //    };
   //    result = vm_bind(dev, log_obj, &bind);
   //    if (result != VK_SUCCESS)
   //       goto fail_addr;
   // }

   // va->base.ops = &nvkmd_nvgpu_va_ops;
   // va->base.dev = &dev->base;
   // va->base.flags = flags;
   // va->base.pte_kind = pte_kind;
   // va->base.size_B = size_B;

   // *va_out = &va->base;

   // return VK_SUCCESS;

// fail_addr:
//    free_heap_addr(dev, flags, va->base.addr, size_B);
// fail_alloc:
//    FREE(va);

//    return result;
}

static void
nvkmd_nvgpu_va_free(struct nvkmd_va *_va)
{
   struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(_va->dev);
   struct nvkmd_nvgpu_va *va = nvkmd_nvgpu_va(_va);
   // VkResult result = VK_SUCCESS;

   printf("unimpl: nvkmd_nvgpu_va_free\n");

   // STATIC_ASSERT(VK_SUCCESS == 0);

   // {
   //    struct drm_nvgpu_vm_bind_op bind = {
   //       .op = DRM_nvgpu_VM_BIND_OP_UNMAP,
   //       .addr = va->base.addr,
   //       .range = va->base.size_B,
   //    };
   //    result |= vm_bind(dev, NULL, &bind);
   // }

   // if (va->base.flags & NVKMD_VA_SPARSE) {
   //    struct drm_nvgpu_vm_bind_op bind = {
   //       .op = DRM_nvgpu_VM_BIND_OP_UNMAP,
   //       .addr = va->base.addr,
   //       .range = va->base.size_B,
   //       .flags = DRM_nvgpu_VM_BIND_SPARSE,
   //    };
   //    result |= vm_bind(dev, NULL, &bind);
   // }

   // /* If unbinding fails, we leak the VA range */
   // if (result == VK_SUCCESS)
   //    free_heap_addr(dev, va->base.flags, va->base.addr, va->base.size_B);

   // FREE(va);
}

static VkResult
nvkmd_nvgpu_va_bind_mem(struct nvkmd_va *_va,
                          struct vk_object_base *log_obj,
                          uint64_t va_offset_B,
                          struct nvkmd_mem *_mem,
                          uint64_t mem_offset_B,
                          uint64_t range_B)
{
   // struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(_va->dev);
   // struct nvkmd_nvgpu_va *va = nvkmd_nvgpu_va(_va);
   // struct nvkmd_nvgpu_mem *mem = nvkmd_nvgpu_mem(_mem);

   // assert(_mem->dev == _va->dev);

   // struct drm_nvgpu_vm_bind_op bind = {
   //    .op = DRM_nvgpu_VM_BIND_OP_MAP,
   //    .handle = mem->bo->handle,
   //    .addr = va->base.addr + va_offset_B,
   //    .range = range_B,
   //    .bo_offset = mem_offset_B,
   //    .flags = va->base.pte_kind,
   // };
   // return vm_bind(dev, log_obj, &bind);

   printf("unimpl: nvkmd_nvgpu_va_bind_mem\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VkResult
nvkmd_nvgpu_va_unbind(struct nvkmd_va *_va,
                        struct vk_object_base *log_obj,
                        uint64_t va_offset_B,
                        uint64_t range_B)
{
   // struct nvkmd_nvgpu_dev *dev = nvkmd_nvgpu_dev(_va->dev);
   // struct nvkmd_nvgpu_va *va = nvkmd_nvgpu_va(_va);

   // struct drm_nvgpu_vm_bind_op bind = {
   //    .op = DRM_nvgpu_VM_BIND_OP_MAP,
   //    .addr = va->base.addr + va_offset_B,
   //    .range = range_B,
   // };
   // return vm_bind(dev, log_obj, &bind);

   printf("unimpl: nvkmd_nvgpu_va_unbind\n");
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

const struct nvkmd_va_ops nvkmd_nvgpu_va_ops = {
   .free = nvkmd_nvgpu_va_free,
   .bind_mem = nvkmd_nvgpu_va_bind_mem,
   .unbind = nvkmd_nvgpu_va_unbind,
};
