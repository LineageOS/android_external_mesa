#include <stddef.h>
#include "drm-uapi/nvgpu.h"
#include "nvkmd/nvkmd.h"
#include "vk_drm_syncobj.h"
#include "util/vma.h"

#include "drm-uapi/nouveau_drm.h"

#include <sys/ioctl.h>
#include <sys/types.h>
struct nvkmd_nvgpu_pdev {
   struct nvkmd_pdev base;

   // /* Used for get_vram_used() */
   // struct nouveau_ws_device *ws_dev;

   int primary_fd;
   int render_fd;
   int ctrl_fd;
   int host1x_fence_fd; /* /dev/host1x-fence: syncpoint <-> sync_file, or -1 */

   struct vk_sync_type syncobj_sync_type;
   const struct vk_sync_type *sync_types[2];
};

NVKMD_DECL_SUBCLASS(pdev, nvgpu);

VkResult nvkmd_nvgpu_try_create_pdev(struct _drmDevice *drm_device,
                                       struct vk_object_base *log_obj,
                                       enum nvk_debug debug_flags,
                                       struct nvkmd_pdev **pdev_out);


                                       
// #define NVKMD_NVGPU_HEAP_START ((uint64_t)4096)
// #define NVKMD_NVGPU_HEAP_END ((uint64_t)(1ull << 38))

#define NVKMD_NVGPU_HEAP_START ((uint64_t)0x0000000004000000)
#define NVKMD_NVGPU_HEAP_END ((uint64_t)(1ull << 37))

#define NVKMD_NVGPU_REPLAY_HEAP_START NVKMD_NVGPU_HEAP_END
#define NVKMD_NVGPU_REPLAY_HEAP_END \
   ((uint64_t)(1ull << 38)) // xxx

#define NVGPU_GPFIFO_SIZE 0x1000 // what nvidia passes

struct nvkmd_nvgpu_dev {
   struct nvkmd_dev base;

   int ctrl_fd;
   int nvmap_fd;
   // int modeset_fd;
   // int host1x_fence_fd;

   // struct nouveau_ws_device *ws_dev;

   int heap_as_fd;
   struct nvgpu_as_va_region* regions;
   size_t regions_size;

   simple_mtx_t heap_mutex;
   struct util_vma_heap heap;
   struct util_vma_heap replay_heap;
};

NVKMD_DECL_SUBCLASS(dev, nvgpu);

VkResult nvkmd_nvgpu_create_dev(struct nvkmd_pdev *pdev,
                                  struct vk_object_base *log_obj,
                                  struct nvkmd_dev **dev_out);

struct nvkmd_nvgpu_mem {
   struct nvkmd_mem base;
   uint32_t nvmap_handle; /* 0 for imported dma-bufs */
   int dmabuf_fd;         /* imported dma-buf (owned), or -1 */
};
NVKMD_DECL_SUBCLASS(mem, nvgpu);

/* Returns a new dma-buf fd for mem (caller closes), or -1 with errno set. */
int nvkmd_nvgpu_mem_get_dmabuf_fd(struct nvkmd_nvgpu_mem *mem);

VkResult nvkmd_nvgpu_alloc_mem(struct nvkmd_dev *dev,
                                 struct vk_object_base *log_obj,
                                 uint64_t size_B, uint64_t align_B,
                                 enum nvkmd_mem_flags flags,
                                 struct nvkmd_mem **mem_out);

VkResult nvkmd_nvgpu_alloc_tiled_mem(struct nvkmd_dev *dev,
                                       struct vk_object_base *log_obj,
                                       uint64_t size_B, uint64_t align_B,
                                       uint8_t pte_kind, uint16_t tile_mode,
                                       enum nvkmd_mem_flags flags,
                                       struct nvkmd_mem **mem_out);

VkResult nvkmd_nvgpu_import_dma_buf(struct nvkmd_dev *dev,
                                      struct vk_object_base *log_obj,
                                      int fd, struct nvkmd_mem **mem_out);

struct nvkmd_nvgpu_bind {
   uint64_t offset;
   uint64_t size;
};

struct nvkmd_nvgpu_va {
   struct nvkmd_va base;


   struct nvkmd_nvgpu_bind* binds;
   size_t binds_size;
   size_t binds_capacity;
   // int fd;
};

NVKMD_DECL_SUBCLASS(va, nvgpu);

struct nvkmd_nvgpu_exec_ctx {
   struct nvkmd_ctx base;

   int channel_fd;
   int tsg_fd;
   uint32_t veid;
   uint64_t copy_object_id;
   uint64_t threeD_object_id;
   uint64_t twoD_object_id;
   uint64_t m2mf_object_id;
   uint64_t compute_object_id;
   // struct nvkmd_mem *notifier;
   // struct nvkmd_mem *userD;
   struct nvkmd_mem *gp_fifo;
   struct nvkmd_mem *zcull_buf;
   struct nvkmd_mem *flush_push; /* WFI + L2 flush + sysmembar, see ctx.c */
   uint32_t flush_push_size_B;
   uint32_t inval_push_size_B;   /* WFI + L2 flush dirty + L2 sysmem invalidate, at +0x800 */
   bool l2_inval;                /* NVK_NVGPU_L2_INVALIDATE (default on) */

   int push_count;
   bool is_fence_filled;
   struct nvgpu_fence fence;
   // struct nvkmd_mem *cmdBuf;
   // NvHandle hCtxDma;
   // NvHandle hChannel;
   // struct {
	//    NvHandle hCopy;
	//    NvHandle hEng2d;
	//    NvHandle hEng3d;
	//    NvHandle hM2mf;
	//    NvHandle hCompute;
   // } subchannels;
   // int osEvent;
   // struct NvRmSemSurf *semSurf;
   // uint64_t wSeq;
   // uint64_t gpGet;
   // uint64_t gpPut;
};

NVKMD_DECL_SUBCLASS(ctx, nvgpu_exec);

VkResult nvkmd_nvgpu_alloc_va(struct nvkmd_dev *dev,
                                struct vk_object_base *log_obj,
                                enum nvkmd_va_flags flags, uint8_t pte_kind,
                                uint64_t size_B, uint64_t align_B,
                                uint64_t fixed_addr, struct nvkmd_va **va_out);


struct nvkmd_nvgpu_bind_ctx {
   struct nvkmd_ctx base;

   // struct nouveau_ws_device *ws_dev;

   // struct drm_nouveau_sync req_wait[NVKMD_NOUVEAU_MAX_SYNCS];
   // struct drm_nouveau_sync req_sig[NVKMD_NOUVEAU_MAX_SYNCS];
   // struct drm_nouveau_vm_bind_op req_ops[NVKMD_NOUVEAU_MAX_BINDS];
   // struct drm_nouveau_vm_bind req;
};

NVKMD_DECL_SUBCLASS(ctx, nvgpu_bind);

VkResult nvkmd_nvgpu_create_ctx(struct nvkmd_dev *dev,
                                  struct vk_object_base *log_obj,
                                  enum nvkmd_engines engines,
                                  struct nvkmd_ctx **ctx_out);

struct nvkmd_nvgpu_sync {
   struct vk_sync base;

   bool initialized;
   uint32_t syncpoint_id;

   int64_t local_offset; // offset from drm value to logical value
};

void
nvkmd_nvgpu_sync_finish(struct vk_device *device,
                       struct vk_sync *sync);

static inline bool
vk_sync_type_is_nvkmd_nvgpu_sync(const struct vk_sync_type *type)
{
   return type->finish == nvkmd_nvgpu_sync_finish;
}

static inline struct nvkmd_nvgpu_sync *
vk_sync_as_nvgpu_sync(struct vk_sync *sync)
{
   if (!vk_sync_type_is_nvkmd_nvgpu_sync(sync->type))
      return NULL;

   return container_of(sync, struct nvkmd_nvgpu_sync, base);
}

struct vk_sync_type
nvkmd_nvgpu_sync_get_type(struct nvkmd_nvgpu_pdev *pdev);


static inline int nvgpu_ioctl(int fd, int num, void* ptr) {
   while(true) {
      if (ioctl(fd, num, ptr) == -1) {
         if (errno == EAGAIN) {
            continue;
         }
         return -1;
      }
      return 0;
   }
}
