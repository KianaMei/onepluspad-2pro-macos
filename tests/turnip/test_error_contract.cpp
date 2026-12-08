// SPDX-License-Identifier: MIT
// Host contract test for Turnip Darwin staged capacity recovery, 32-bit shared
// ring wrap/aging across 2^31, transport failure handling, and VA teardown.

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif
#ifndef MIN2
#define MIN2(A, B) ((A) < (B) ? (A) : (B))
#endif
#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif
#ifndef unlikely
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

typedef int kern_return_t;
typedef uint32_t io_connect_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef uint64_t VkDeviceSize;
typedef void *dispatch_queue_t;
typedef void *dispatch_source_t;
typedef pthread_mutex_t mtx_t;

static inline int mtx_lock(mtx_t *m) { return pthread_mutex_lock(m); }
static inline int mtx_unlock(mtx_t *m) { return pthread_mutex_unlock(m); }

struct u_rwlock {
   int dummy;
};
static inline void u_rwlock_rdlock(struct u_rwlock *) {}
static inline void u_rwlock_rdunlock(struct u_rwlock *) {}
static inline void dispatch_source_cancel(dispatch_source_t) {}
static inline void dispatch_sync_f(dispatch_queue_t, void *ctx, void (*fn)(void *)) {
   if (fn)
      fn(ctx);
}
static inline void dispatch_release(void *) {}
static inline void vk_free(const void *, void *p) { free(p); }

static constexpr kern_return_t KERN_SUCCESS = 0;
static constexpr kern_return_t kIOReturnBadArgument = (kern_return_t)0xe00002c2u;
static constexpr kern_return_t kIOReturnTimeout = (kern_return_t)0xe00002d6u;
static constexpr kern_return_t kIOReturnNotReady = (kern_return_t)0xe00002d8u;
static constexpr kern_return_t kIOReturnNoMemory = (kern_return_t)0xe00002bdu;
static constexpr kern_return_t kIOReturnNoResources = (kern_return_t)0xe00002beu;
static constexpr kern_return_t kIOReturnNoDevice = (kern_return_t)0xe00002c0u;
static constexpr kern_return_t kIOReturnNotResponding = (kern_return_t)0xe00002edu;
static constexpr kern_return_t kIOReturnIOError = (kern_return_t)0xe00002cau;
static constexpr kern_return_t kIOReturnBusy = (kern_return_t)0xe00002d1u;
static constexpr kern_return_t kIOReturnUnsupported = (kern_return_t)0xe00002c7u;

enum {
   kIOMapAnywhere = 1u,
   kIOMapWriteCombineCache = 2u,
   kIOMapCopybackCache = 4u,
   kIOMapReadOnly = 8u,
};
#ifndef NATIVE_ADRENO_FENCE_PAGE_ABI
#define NATIVE_ADRENO_FENCE_PAGE_ABI 1
enum {
   NativeAdrenoFencePageType = 0x464Eu,
   NativeAdrenoFencePageMagic = (uint32_t)('F') << 24 | (uint32_t)('N') << 16 |
                                (uint32_t)('C') << 8 | (uint32_t)('1'),
   NativeAdrenoFencePageVersion = 2u,
   NativeAdrenoFenceFlagLost = 1u << 0,
   NativeAdrenoFenceFlagPolling = 1u << 1,
   NativeAdrenoFenceFlagRecovering = 1u << 2,
};
struct NativeAdrenoAbiFencePage {
   uint32_t magic;
   uint32_t version;
   uint32_t retired;
   uint32_t flags;
   uint32_t recovery_epoch;
   uint32_t reserved;
};
#endif

enum VkResult {
   VK_SUCCESS = 0,
   VK_NOT_READY = 1,
   VK_TIMEOUT = 2,
   VK_ERROR_OUT_OF_HOST_MEMORY = -1,
   VK_ERROR_OUT_OF_DEVICE_MEMORY = -2,
   VK_ERROR_INITIALIZATION_FAILED = -3,
   VK_ERROR_DEVICE_LOST = -4,
   VK_ERROR_MEMORY_MAP_FAILED = -5,
   VK_ERROR_FEATURE_NOT_PRESENT = -8,
   VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS = -1000257000,
   VK_ERROR_INVALID_EXTERNAL_HANDLE = -1000072003,
};

typedef uint32_t VkMemoryPropertyFlags;

enum tu_bo_alloc_flags {
   TU_BO_ALLOC_NO_FLAGS = 0,
   TU_BO_ALLOC_ALLOW_DUMP = 1 << 0,
   TU_BO_ALLOC_GPU_READ_ONLY = 1 << 1,
   TU_BO_ALLOC_REPLAYABLE = 1 << 2,
   TU_BO_ALLOC_INTERNAL_RESOURCE = 1 << 3,
   TU_BO_ALLOC_IMPLICIT_SYNC = 1 << 4,
};

enum tu_sparse_vma_flags {
   TU_SPARSE_VMA_NONE = 0,
   TU_SPARSE_VMA_REPLAYABLE = 1 << 0,
   TU_SPARSE_VMA_MAP_ZERO = 1 << 1,
};

enum vk_sync_wait_flags {
   VK_SYNC_WAIT_COMPLETE = 0,
   VK_SYNC_WAIT_ANY = 1 << 0,
   VK_SYNC_WAIT_PENDING = 1 << 1,
};

enum vk_sync_features {
   VK_SYNC_FEATURE_BINARY = 1 << 0,
   VK_SYNC_FEATURE_GPU_WAIT = 1 << 1,
   VK_SYNC_FEATURE_GPU_MULTI_WAIT = 1 << 2,
   VK_SYNC_FEATURE_CPU_WAIT = 1 << 3,
   VK_SYNC_FEATURE_CPU_RESET = 1 << 4,
   VK_SYNC_FEATURE_WAIT_ANY = 1 << 5,
   VK_SYNC_FEATURE_WAIT_PENDING = 1 << 6,
};

enum {
   NativeAdrenoMethodQuery = 1,
   NativeAdrenoMethodBoAlloc = 2,
   NativeAdrenoMethodBoMap = 3,
   NativeAdrenoMethodBoFree = 4,
   NativeAdrenoMethodSubmit = 5,
   NativeAdrenoMethodWaitFence = 6,
   NativeAdrenoMethodGetTimestamp = 7,
   NativeAdrenoMethodGetStatus = 8,
   NativeAdrenoMethodSetMetadata = 9,
   NativeAdrenoMethodGetMetadata = 10,
   NativeAdrenoMethodCreateQueue = 11,
   NativeAdrenoMethodCloseQueue = 12,
   NativeAdrenoMethodBoCpuMap = 13,
   NativeAdrenoMethodBoCpuUnmap = 14,
   NativeAdrenoMethodGetDeviceInfo = 15,
   NativeAdrenoMethodBoImport = 16,
};

enum {
   NativeAdrenoParamsHostImport = 1u << 0,
   NativeAdrenoParamsOwnedCoherent = 1u << 1,
};

enum {
   NativeAdrenoAbiMaxBuffers = 128,
   TU_MAX_QUEUE_FAMILIES = 4,
};

struct NativeAdrenoAbiDeviceInfo {
   uint64_t va_start;
   uint64_t va_size;
};

struct NativeAdrenoAbiParams {
   uint64_t max_bo_bytes;
   uint32_t flags;
};

struct NativeAdrenoAbiBoAlloc {
   uint64_t bytes;
   uint32_t align_log2;
   uint32_t contiguous;
};

struct NativeAdrenoAbiBoAllocReply {
   uint64_t handle;
};

struct NativeAdrenoAbiBoImport {
   uint64_t address;
   uint64_t bytes;
};

struct NativeAdrenoAbiBoMap {
   uint64_t handle;
   uint64_t iova;
   uint32_t permissions;
   uint32_t writeback;
   uint32_t shareability;
};

struct NativeAdrenoAbiBoMapReply {
   uint64_t mapped;
};

struct NativeAdrenoAbiBoFree {
   uint64_t handle;
};

struct NativeAdrenoAbiBoCpuMap {
   uint64_t handle;
};

struct NativeAdrenoAbiBoCpuMapReply {
   uint32_t token;
};

struct NativeAdrenoAbiBoCpuUnmap {
   uint64_t handle;
   uint32_t token;
};

struct NativeAdrenoAbiWaitFence {
   uint64_t fence;
   uint64_t timeout_ns;
};

struct NativeAdrenoAbiStatus {
   uint64_t faults;
   uint64_t suspends;
};

struct NativeAdrenoAbiSubmitBuffer {
   uint64_t handle;
   uint64_t iova;
   uint64_t bytes;
};

struct NativeAdrenoAbiSubmit {
   uint32_t buffer_count;
   uint32_t queue;
   NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
};

struct NativeAdrenoAbiSubmitReply {
   uint64_t fence;
};

#define container_of(ptr, sample, member) \
   ((sample *)((char *)(ptr) - offsetof(sample, member)))

template <typename T>
static inline T p_atomic_read(const T *v) {
   return __atomic_load_n(v, __ATOMIC_ACQUIRE);
}
template <typename T, typename U>
static inline void p_atomic_set(T *v, U val) {
   __atomic_store_n(v, (T)val, __ATOMIC_RELEASE);
}
template <typename T>
static inline T p_atomic_inc(T *v) {
   return __atomic_fetch_add(v, 1, __ATOMIC_ACQ_REL);
}
template <typename T>
static inline T p_atomic_inc_return(T *v) {
   return __atomic_add_fetch(v, 1, __ATOMIC_ACQ_REL);
}
template <typename T, typename U>
static inline void p_atomic_add(T *v, U delta) {
   (void)__atomic_add_fetch(v, (T)delta, __ATOMIC_ACQ_REL);
}
template <typename T, typename U>
static inline T p_atomic_add_return(T *v, U delta) {
   return __atomic_add_fetch(v, (T)delta, __ATOMIC_ACQ_REL);
}
template <typename T>
static inline bool p_atomic_dec_zero(T *v) {
   return __atomic_sub_fetch(v, 1, __ATOMIC_ACQ_REL) == 0;
}
template <typename T>
static inline T p_atomic_cmpxchg(T *v, T expected, T desired) {
   __atomic_compare_exchange_n(v, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
   return expected;
}

struct list_head {
   struct list_head *prev;
   struct list_head *next;
};
static inline void list_inithead(struct list_head *item) {
   item->prev = item->next = item;
}
static inline void list_addtail(struct list_head *item, struct list_head *head) {
   item->prev = head->prev;
   item->next = head;
   head->prev->next = item;
   head->prev = item;
}
static inline void list_del(struct list_head *item) {
   item->prev->next = item->next;
   item->next->prev = item->prev;
   item->prev = item->next = nullptr;
}
#define list_for_each_entry(type, pos, head, member) \
   for (type *pos = container_of((head)->next, type, member); \
        &pos->member != (head); \
        pos = container_of(pos->member.next, type, member))

template <typename... Args>
static inline void consume_args(const Args &...) {}

#define MESA_TRACE_FUNC() ((void)0)
#define TU_RMV(...) ((void)0)
#define mesa_loge(...) consume_args(__VA_ARGS__)
#define mesa_logi(...) consume_args(__VA_ARGS__)
#define mesa_logw(...) consume_args(__VA_ARGS__)
#define vk_error(dev, err) ((void)(dev), (err))
#define vk_errorf(dev, err, ...) (consume_args(dev, __VA_ARGS__), (err))

static bool g_use_real_clock = false;
static uint64_t g_fake_now_ns = 10000000000ull;
static inline uint64_t os_time_get_nano(void) {
   if (__atomic_load_n(&g_use_real_clock, __ATOMIC_RELAXED)) {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
   }
   return __atomic_load_n(&g_fake_now_ns, __ATOMIC_RELAXED);
}
static inline void advance_fake_now_ns(uint64_t delta) {
   __atomic_add_fetch(&g_fake_now_ns, delta, __ATOMIC_RELAXED);
}

static size_t g_usleep_calls = 0;
static uint64_t g_usleep_total_us = 0;
static void (*g_on_usleep_hook)(unsigned int) = nullptr;
static inline int test_usleep(unsigned int usec) {
   __atomic_add_fetch(&g_usleep_calls, 1, __ATOMIC_RELAXED);
   __atomic_add_fetch(&g_usleep_total_us, usec, __ATOMIC_RELAXED);
   if (__atomic_load_n(&g_use_real_clock, __ATOMIC_RELAXED))
      return ::usleep(usec);
   advance_fake_now_ns((uint64_t)usec * 1000ull);
   if (g_on_usleep_hook)
      g_on_usleep_hook(usec);
   return 0;
}

static inline bool debug_get_bool_option(const char *, bool def) { return def; }

/* Minimal rb_tree backing compatible with Mesa's rb_tree APIs used in tu_knl_darwin. */
struct rb_node {
   struct rb_node *left;
   struct rb_node *right;
   struct rb_node *parent;
   std::uintptr_t magic;
};

struct rb_tree {
   struct rb_node *root;
   std::vector<struct rb_node *> *nodes;
};

#define rb_node_data(type, node, field) container_of(node, type, field)

static inline void rb_tree_init(struct rb_tree *T) {
   T->root = nullptr;
   T->nodes = nullptr;
}
static inline struct rb_node *rb_tree_first(struct rb_tree *T) {
   if (!T->nodes || T->nodes->empty())
      return nullptr;
   return T->nodes->front();
}
static inline struct rb_node *rb_tree_last(struct rb_tree *T) {
   if (!T->nodes || T->nodes->empty())
      return nullptr;
   return T->nodes->back();
}
template <typename Cmp>
static inline void rb_tree_insert(struct rb_tree *T, struct rb_node *node, Cmp cmp) {
   if (!T->nodes)
      T->nodes = new std::vector<struct rb_node *>();
   auto it = T->nodes->begin();
   while (it != T->nodes->end() && cmp(*it, node) < 0)
      ++it;
   T->nodes->insert(it, node);
   T->root = T->nodes->empty() ? nullptr : T->nodes->front();
   node->left = node->right = node->parent = nullptr;
}
static inline void rb_tree_remove(struct rb_tree *T, struct rb_node *node) {
   if (!T->nodes)
      return;
   for (auto it = T->nodes->begin(); it != T->nodes->end(); ++it) {
      if (*it == node) {
         T->nodes->erase(it);
         break;
      }
   }
   if (T->nodes->empty()) {
      delete T->nodes;
      T->nodes = nullptr;
      T->root = nullptr;
   } else {
      T->root = T->nodes->front();
   }
}

struct vk_device {
   bool lost;
   int alloc;
};

static inline int vk_device_is_lost_no_report(struct vk_device *dev) {
   return __atomic_load_n(&dev->lost, __ATOMIC_ACQUIRE) ? 1 : 0;
}
static inline int vk_device_is_lost(struct vk_device *dev) {
   return vk_device_is_lost_no_report(dev);
}
static inline VkResult vk_device_set_lost(struct vk_device *dev, const char *, ...) {
   __atomic_store_n(&dev->lost, true, __ATOMIC_RELEASE);
   return VK_ERROR_DEVICE_LOST;
}

struct vk_object_base {};

struct vk_memory_budget {
   uint64_t heap_used[16];
};
static inline uint64_t vk_memory_budget_used(const struct vk_memory_budget *budget, uint32_t heap) {
   return p_atomic_read(&budget->heap_used[heap]);
}

struct tu_memory_heap {
   uint64_t size;
};

struct tu_physical_device {
   struct vk_memory_budget *memory_budget;
   struct tu_memory_heap heap;
   uint64_t va_start;
   uint64_t va_size;
   uint64_t max_bo_size;
};

struct tu_bo {
   uint32_t gem_handle;
   uint64_t size;
   uint64_t iova;
   const char *name;
   int32_t refcnt;
   bool implicit_sync;
   struct vk_object_base *base;
   uint64_t unique_id;
   uint64_t darwin_handle;
   uint64_t darwin_alloc_size;
   bool darwin_read_only;
   void *map;
   uint32_t darwin_token;
   bool never_unmap;
};

struct tu_sparse_vma {
   enum tu_sparse_vma_flags flags;
   struct {
      uint64_t iova;
      uint64_t size;
      bool backs_lazy_bo;
   } msm;
};

struct tu_queue;

struct tu_device {
   struct vk_device vk;
   struct tu_physical_device *physical_device;
   void *darwin_retire;
   struct tu_queue *queues[TU_MAX_QUEUE_FAMILIES];
   int queue_count[TU_MAX_QUEUE_FAMILIES];
   uint64_t fault_count;
   bool bo_sizes;
   struct u_rwlock dma_bo_lock;
   pthread_mutex_t submit_mutex = PTHREAD_MUTEX_INITIALIZER;
   pthread_cond_t timeline_cond = PTHREAD_COND_INITIALIZER;
};

struct tu_queue {
   struct tu_device *device;
   uint32_t msm_queue_id;
   int fence;
};

struct tu_device_memory {
   struct {
      struct vk_object_base base;
      VkDeviceSize size;
   } vk;
   VkDeviceSize size;
   struct tu_bo *bo;
   uint64_t iova;
   bool lazy;
   bool lazy_initialized;
   mtx_t lazy_mutex;
   struct tu_sparse_vma lazy_vma;
};

struct tu_u_trace_submission_data {
   uint64_t gpu_ts_offset;
};

struct vk_sync {
   bool is_timeline;
};

struct vk_sync_wait {
   struct vk_sync *sync;
   uint64_t wait_value;
};

struct vk_sync_signal {
   struct vk_sync *sync;
   uint64_t signal_value;
};

struct vk_sync_type {
   size_t size;
   enum vk_sync_features features;
   VkResult (*init)(struct vk_device *, struct vk_sync *, uint64_t);
   void (*finish)(struct vk_device *, struct vk_sync *);
   VkResult (*reset)(struct vk_device *, struct vk_sync *);
   VkResult (*move)(struct vk_device *, struct vk_sync *, struct vk_sync *);
   VkResult (*wait)(struct vk_device *, struct vk_sync *, uint64_t, enum vk_sync_wait_flags, uint64_t);
   VkResult (*wait_many)(struct vk_device *, uint32_t, const struct vk_sync_wait *, enum vk_sync_wait_flags, uint64_t);
};

struct vk_sync_timeline_state {
   mtx_t mutex;
   uint64_t highest_past;
   uint64_t highest_pending;
   struct list_head pending_points;
};

struct vk_sync_timeline {
   struct vk_sync sync;
   struct vk_sync_timeline_state *state;
};

struct vk_sync_timeline_point {
   struct list_head link;
   uint64_t value;
   alignas(8) struct vk_sync sync;
   uint64_t fence_storage[2];
};

static inline struct vk_sync_timeline *vk_sync_as_timeline(struct vk_sync *sync) {
   return (sync && sync->is_timeline) ? container_of(sync, struct vk_sync_timeline, sync) : nullptr;
}

struct util_dynarray {
   void *data;
   size_t size;
};
#define util_dynarray_num_elements(a, type) ((unsigned)((a)->size / sizeof(type)))
#define util_dynarray_element(a, type, idx) (((type *)(a)->data) + (idx))

struct tu_darwin_queue_submit {
   struct util_dynarray commands;
   struct util_dynarray starts;
   unsigned bad;
};

static inline unsigned darwin_check_mode(void) { return 0; }
static uint64_t darwin_size_class(uint64_t s) { return (s + 4095ull) & ~4095ull; }
static bool darwin_small(uint64_t s) { return s <= (1ull << 20); }
static uint64_t darwin_cache_small_budget(void) { return 16ull << 20; }
static uint64_t darwin_cache_budget(void) { return 96ull << 20; }

/* Test hooks controlling simulated IOKit, kernel NativeAdrenoRing, memory, and VA behaviors */
struct MockState {
   kern_return_t bo_alloc_kr = KERN_SUCCESS;
   std::vector<kern_return_t> bo_alloc_sequence;
   size_t bo_alloc_calls = 0;
   uint64_t next_handle = 1;
   std::vector<kern_return_t> bo_map_sequence;
   size_t bo_map_calls = 0;
   kern_return_t bo_free_kr = KERN_SUCCESS;
   size_t bo_free_calls = 0;
   bool bo_free_restores_alloc = false;
   bool bo_free_restores_import = false;
   bool bo_free_restores_va = false;
   bool bo_free_restores_map = false;
   kern_return_t bo_import_kr = KERN_SUCCESS;
   std::vector<kern_return_t> bo_import_sequence;
   size_t bo_import_calls = 0;
   kern_return_t bo_cpu_map_kr = KERN_SUCCESS;
   uint32_t bo_cpu_map_token = 77;
   kern_return_t map_mem64_kr = KERN_SUCCESS;
   mach_vm_address_t map_mem64_addr = 0x10000000ull;
   mach_vm_size_t map_mem64_len = 0;
   kern_return_t unmap_mem64_kr = KERN_SUCCESS;
   kern_return_t bo_cpu_unmap_kr = KERN_SUCCESS;
   kern_return_t wait_fence_kr = KERN_SUCCESS;
   std::atomic<size_t> wait_fence_calls{0};
   std::atomic<uint32_t> wait_fence_last{0};
   uint32_t complete_fence_on_blocking_wait = 0;
   bool use_kernel_ring_model = false;
   std::atomic<uint64_t> ring_issued{0};
   std::atomic<uint32_t> ring_completed{0};
   kern_return_t status_kr = KERN_SUCCESS;
   uint64_t status_faults = 0;
   uint64_t status_suspends = 0;
   kern_return_t submit_kr = KERN_SUCCESS;
   uint64_t submit_reply_fence = 1;
   bool force_short_reply = false;
   bool simulate_va_full = false;
   void (*after_wait_fence_hook)(uint32_t) = nullptr;
   std::vector<std::string> cleanup_order;
} g_mock;

static void reset_mock() {
   g_mock.bo_alloc_kr = KERN_SUCCESS;
   g_mock.bo_alloc_sequence.clear();
   g_mock.bo_alloc_calls = 0;
   g_mock.next_handle = 1;
   g_mock.bo_map_sequence.clear();
   g_mock.bo_map_calls = 0;
   g_mock.bo_free_kr = KERN_SUCCESS;
   g_mock.bo_free_calls = 0;
   g_mock.bo_free_restores_alloc = false;
   g_mock.bo_free_restores_import = false;
   g_mock.bo_free_restores_va = false;
   g_mock.bo_free_restores_map = false;
   g_mock.bo_import_kr = KERN_SUCCESS;
   g_mock.bo_import_sequence.clear();
   g_mock.bo_import_calls = 0;
   g_mock.bo_cpu_map_kr = KERN_SUCCESS;
   g_mock.bo_cpu_map_token = 77;
   g_mock.map_mem64_kr = KERN_SUCCESS;
   g_mock.map_mem64_addr = 0x10000000ull;
   g_mock.map_mem64_len = 0;
   g_mock.unmap_mem64_kr = KERN_SUCCESS;
   g_mock.bo_cpu_unmap_kr = KERN_SUCCESS;
   g_mock.wait_fence_kr = KERN_SUCCESS;
   g_mock.wait_fence_calls.store(0, std::memory_order_relaxed);
   g_mock.wait_fence_last.store(0, std::memory_order_relaxed);
   g_mock.complete_fence_on_blocking_wait = 0;
   g_mock.use_kernel_ring_model = false;
   g_mock.ring_issued.store(0, std::memory_order_relaxed);
   g_mock.ring_completed.store(0, std::memory_order_relaxed);
   g_mock.status_kr = KERN_SUCCESS;
   g_mock.status_faults = 0;
   g_mock.status_suspends = 0;
   g_mock.submit_kr = KERN_SUCCESS;
   g_mock.submit_reply_fence = 1;
   g_mock.force_short_reply = false;
   g_mock.simulate_va_full = false;
   g_mock.after_wait_fence_hook = nullptr;
   g_mock.cleanup_order.clear();
   g_usleep_calls = 0;
   g_usleep_total_us = 0;
   g_on_usleep_hook = nullptr;
   __atomic_store_n(&g_use_real_clock, false, __ATOMIC_RELAXED);
}

static struct tu_bo g_bo_slots[64];

static bool mock_kernel_issued_fence(uint32_t fence) {
   const uint64_t issued = g_mock.ring_issued.load(std::memory_order_acquire);
   return fence && ((issued >> 32) || fence <= issued) && (int32_t)((uint32_t)issued - fence) >= 0;
}

static kern_return_t IOConnectCallStructMethod(io_connect_t, uint32_t method, const void *in,
                                               size_t, void *out, size_t *out_bytes) {
   if (g_mock.force_short_reply && out && out_bytes && *out_bytes > 0) {
      *out_bytes -= 1;
      return KERN_SUCCESS;
   }
   switch (method) {
   case NativeAdrenoMethodBoAlloc: {
      size_t idx = g_mock.bo_alloc_calls++;
      if (idx < g_mock.bo_alloc_sequence.size()) {
         kern_return_t kr = g_mock.bo_alloc_sequence[idx];
         if (kr != KERN_SUCCESS)
            return kr;
      } else if (g_mock.bo_alloc_kr != KERN_SUCCESS) {
         return g_mock.bo_alloc_kr;
      }
      auto *rep = static_cast<NativeAdrenoAbiBoAllocReply *>(out);
      rep->handle = g_mock.next_handle++;
      if (rep->handle >= ARRAY_SIZE(g_bo_slots))
         rep->handle = 1;
      g_bo_slots[rep->handle].gem_handle = 0;
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodBoImport: {
      size_t idx = g_mock.bo_import_calls++;
      if (idx < g_mock.bo_import_sequence.size()) {
         kern_return_t kr = g_mock.bo_import_sequence[idx];
         if (kr != KERN_SUCCESS)
            return kr;
      } else if (g_mock.bo_import_kr != KERN_SUCCESS) {
         return g_mock.bo_import_kr;
      }
      auto *rep = static_cast<NativeAdrenoAbiBoAllocReply *>(out);
      rep->handle = g_mock.next_handle++;
      if (rep->handle >= ARRAY_SIZE(g_bo_slots))
         rep->handle = 1;
      g_bo_slots[rep->handle].gem_handle = 0;
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodBoMap: {
      size_t idx = g_mock.bo_map_calls++;
      if (idx < g_mock.bo_map_sequence.size())
         return g_mock.bo_map_sequence[idx];
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodBoFree:
      g_mock.bo_free_calls++;
      if (g_mock.bo_free_kr == KERN_SUCCESS) {
         if (g_mock.bo_free_restores_alloc)
            g_mock.bo_alloc_kr = KERN_SUCCESS;
         if (g_mock.bo_free_restores_import)
            g_mock.bo_import_kr = KERN_SUCCESS;
         if (g_mock.bo_free_restores_va)
            g_mock.simulate_va_full = false;
         if (g_mock.bo_free_restores_map)
            g_mock.bo_map_sequence.clear();
      }
      return g_mock.bo_free_kr;
   case NativeAdrenoMethodBoCpuMap: {
      if (g_mock.bo_cpu_map_kr != KERN_SUCCESS)
         return g_mock.bo_cpu_map_kr;
      auto *rep = static_cast<NativeAdrenoAbiBoCpuMapReply *>(out);
      rep->token = g_mock.bo_cpu_map_token;
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodBoCpuUnmap:
      g_mock.cleanup_order.push_back("BoCpuUnmap");
      return g_mock.bo_cpu_unmap_kr;
   case NativeAdrenoMethodWaitFence: {
      const auto *req = static_cast<const NativeAdrenoAbiWaitFence *>(in);
      g_mock.wait_fence_calls.fetch_add(1, std::memory_order_relaxed);
      g_mock.wait_fence_last.store((uint32_t)req->fence, std::memory_order_relaxed);
      if (!req->fence || req->fence > UINT32_MAX)
         return kIOReturnBadArgument;
      const uint32_t f32 = (uint32_t)req->fence;
      if (g_mock.use_kernel_ring_model) {
         if (!mock_kernel_issued_fence(f32))
            return kIOReturnBadArgument;
         if (req->timeout_ns > 0 && g_mock.complete_fence_on_blocking_wait == f32)
            g_mock.ring_completed.store(f32, std::memory_order_release);
         const uint32_t done = g_mock.ring_completed.load(std::memory_order_acquire);
         if ((int32_t)(done - f32) >= 0) {
            if (g_mock.after_wait_fence_hook)
               g_mock.after_wait_fence_hook(f32);
            return KERN_SUCCESS;
         }
         if (req->timeout_ns > 0) {
            if (__atomic_load_n(&g_use_real_clock, __ATOMIC_RELAXED))
               ::usleep((unsigned int)MIN2(req->timeout_ns / 1000ull, 5000ull));
            else
               advance_fake_now_ns(req->timeout_ns);
            const uint32_t done_after = g_mock.ring_completed.load(std::memory_order_acquire);
            if ((int32_t)(done_after - f32) >= 0)
               return KERN_SUCCESS;
         }
         return kIOReturnTimeout;
      }
      if (req->timeout_ns > 0 && g_mock.complete_fence_on_blocking_wait == f32) {
         g_mock.wait_fence_kr = KERN_SUCCESS;
         return KERN_SUCCESS;
      }
      if (g_mock.wait_fence_kr == kIOReturnTimeout && req->timeout_ns > 0)
         advance_fake_now_ns(req->timeout_ns);
      return g_mock.wait_fence_kr;
   }
   case NativeAdrenoMethodGetStatus: {
      if (g_mock.status_kr != KERN_SUCCESS)
         return g_mock.status_kr;
      auto *rep = static_cast<NativeAdrenoAbiStatus *>(out);
      rep->faults = g_mock.status_faults;
      rep->suspends = g_mock.status_suspends;
      return KERN_SUCCESS;
   }
   case NativeAdrenoMethodSubmit: {
      if (g_mock.submit_kr != KERN_SUCCESS)
         return g_mock.submit_kr;
      auto *rep = static_cast<NativeAdrenoAbiSubmitReply *>(out);
      if (g_mock.use_kernel_ring_model) {
         uint64_t prev = g_mock.ring_issued.load(std::memory_order_relaxed);
         uint32_t prev32 = (uint32_t)prev;
         uint32_t next32 = (prev32 == UINT32_MAX) ? 1u : (prev32 + 1u);
         g_mock.ring_issued.store(prev + (prev32 == UINT32_MAX ? 2ull : 1ull), std::memory_order_release);
         rep->fence = next32;
      } else {
         rep->fence = g_mock.submit_reply_fence;
      }
      return KERN_SUCCESS;
   }
   default:
      return KERN_SUCCESS;
   }
}

static kern_return_t IOConnectMapMemory64(io_connect_t, uint32_t, int, mach_vm_address_t *addr,
                                          mach_vm_size_t *len, uint32_t) {
   if (g_mock.map_mem64_kr != KERN_SUCCESS)
      return g_mock.map_mem64_kr;
   *addr = g_mock.map_mem64_addr;
   *len = g_mock.map_mem64_len;
   return KERN_SUCCESS;
}

static kern_return_t IOConnectUnmapMemory64(io_connect_t, uint32_t, int, mach_vm_address_t) {
   g_mock.cleanup_order.push_back("IOConnectUnmapMemory64");
   return g_mock.unmap_mem64_kr;
}

static int IOServiceClose(io_connect_t) { return 0; }
static int mach_task_self(void) { return 1; }
static void notify_post(const char *) {}

/* Real globals and structures matching tu_knl_darwin.cc */
struct darwin_retired_bo {
   uint64_t handle, iova, size;
   void *mapping;
   uint32_t token, fence;
   bool cacheable, read_only;
};
struct darwin_cached_bo {
   uint64_t handle, iova, size, stamp;
   void *mapping;
   uint32_t token;
   bool read_only;
   uint64_t cached_ns;
};
struct darwin_bo_cache_stats {
   uint64_t lookups, hits, inserts, evictions, flushes, bytes_peak;
   uint64_t small_lookups, small_hits, small_evictions;
   uint64_t aged, trims, reclaims_asked, reclaims_seen, retries, retry_wins;
};
struct darwin_va_hole {
   struct rb_node by_address, by_size;
   uint64_t start, size;
};
struct darwin_va {
   struct rb_tree address, size;
   bool seeded;
   uint64_t holes, allocs, frees, merges;
   uint64_t used;
};
struct darwin_retire_state {
   pthread_mutex_t lock;
   struct darwin_retired_bo *entries;
   unsigned capacity, head, count;
   VkResult failure;
   uint64_t enqueued, reaped, pressure_waits;
   struct darwin_cached_bo *cache;
   unsigned cache_count, cache_capacity;
   uint64_t cache_bytes, cache_stamp;
   uint64_t small_bytes;
   uint32_t pressure_seen;
   struct darwin_bo_cache_stats cache_stats;
   dispatch_queue_t trim_queue;
   dispatch_source_t trim_timer;
   bool trim_armed;
   struct tu_device *dev;
   uint64_t timeline_seq;
   bool fence_watcher_started;
   bool fence_watcher_stop;
   bool fence_watcher_has_done;
   uint64_t fence_watcher_aged_seq;
   VkResult fence_watcher_error;
   uint32_t fence_watcher_target;
   uint32_t fence_watcher_done;
   pthread_t fence_watcher_thread;
   pthread_cond_t fence_watcher_cond;
   struct tu_device *fence_watcher_dev;
};
static struct darwin_retire_state *darwin_stats_state;

static struct {
   io_connect_t conn;
   bool open;
   unsigned users;
   pthread_mutex_t lock;
   uint32_t inflight[8];
   unsigned inflight_count;
   struct tu_queue **queues;
   unsigned queue_count;
   unsigned queue_capacity;
   uint32_t last_fence;
   uint64_t submitted;
   const NativeAdrenoAbiFencePage *fence_page;
   mach_vm_address_t fence_page_addr;
   uint32_t fence_page_epoch;
   NativeAdrenoAbiDeviceInfo info;
   NativeAdrenoAbiParams params;
} dw;

static pthread_mutex_t darwin_conn_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t darwin_va_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t darwin_devices_lock = PTHREAD_MUTEX_INITIALIZER;
static struct darwin_va darwin_conn_va;
static struct darwin_retire_state *darwin_devices[8];
static volatile uint32_t darwin_memory_pressure;

static void dw_note_failure(uint32_t, kern_return_t) {}
static void darwin_trim_arm(struct darwin_retire_state *) {}
static void darwin_cache_trim(struct tu_device *, struct darwin_retire_state *) {}
static void darwin_cache_age(struct tu_device *, struct darwin_retire_state *) {}
static void darwin_ask_reclaim(struct darwin_retire_state *retire) {
   (void)darwin_memory_pressure;
   p_atomic_inc(&retire->cache_stats.reclaims_asked);
   notify_post("org.unixnu.piano.gpu-reclaim");
}
static bool darwin_past_bo_limit(struct tu_device *, uint64_t, const char *) { return false; }
static bool darwin_cache_get(struct darwin_retire_state *, uint64_t, bool, bool, struct darwin_cached_bo *) { return false; }
static void darwin_note_large_bo(struct tu_device *, uint64_t) {}
static struct tu_bo *tu_device_lookup_bo(struct tu_device *, uint32_t handle) { return &g_bo_slots[handle]; }
static const char *tu_debug_bos_add(struct tu_device *, uint64_t, const char *name) { return name; }
static void tu_debug_bos_del(struct tu_device *, struct tu_bo *) {}
static void tu_dump_bo_init(struct tu_device *, struct tu_bo *) {}
static void tu_dump_bo_del(struct tu_device *, struct tu_bo *) {}
static void darwin_check_bo_live(struct tu_bo *, bool) {}

static int darwin_va_cmp_address(const struct rb_node *a, const struct rb_node *b) {
   const auto *ha = rb_node_data(struct darwin_va_hole, a, by_address);
   const auto *hb = rb_node_data(struct darwin_va_hole, b, by_address);
   return ha->start < hb->start ? -1 : ha->start > hb->start ? 1 : 0;
}
static int darwin_va_cmp_size(const struct rb_node *a, const struct rb_node *b) {
   const auto *ha = rb_node_data(struct darwin_va_hole, a, by_size);
   const auto *hb = rb_node_data(struct darwin_va_hole, b, by_size);
   if (ha->size != hb->size)
      return ha->size < hb->size ? -1 : 1;
   return ha->start < hb->start ? -1 : ha->start > hb->start ? 1 : 0;
}

static VkResult darwin_allocate_iova(struct tu_device *, uint64_t size, uint64_t, enum tu_bo_alloc_flags, uint64_t *iova) {
   if (g_mock.simulate_va_full)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   pthread_mutex_lock(&darwin_va_lock);
   darwin_conn_va.used += size;
   pthread_mutex_unlock(&darwin_va_lock);
   *iova = 0x20000000ull;
   return VK_SUCCESS;
}
static void darwin_free_iova(struct tu_device *, uint64_t, uint64_t size) {
   pthread_mutex_lock(&darwin_va_lock);
   if (darwin_conn_va.used >= size)
      darwin_conn_va.used -= size;
   else
      darwin_conn_va.used = 0;
   pthread_mutex_unlock(&darwin_va_lock);
}

static VkResult (*darwin_timeline_wait_orig)(struct vk_device *, struct vk_sync *, uint64_t,
                                             enum vk_sync_wait_flags, uint64_t) = nullptr;
static int darwin_start_fence_watcher(pthread_t *thread, void *(*entry)(void *), void *arg) {
   return pthread_create(thread, nullptr, entry, arg);
}

#define usleep test_usleep
#define TU_HAS_DARWIN 1
#include "tu_knl_darwin_slice.inc"

static void tu_bo_finish(struct tu_device *dev, struct tu_bo *bo) {
   darwin_bo_finish(dev, bo);
}
static VkResult tu_bo_init_new_explicit_iova(struct tu_device *dev, struct vk_object_base *base,
                                             struct tu_bo **out_bo, uint64_t size, uint64_t align,
                                             uint64_t client_iova, VkMemoryPropertyFlags mem_property,
                                             enum tu_bo_alloc_flags flags, struct tu_sparse_vma *lazy_vma,
                                             const char *name) {
   return darwin_bo_init(dev, base, out_bo, size, align, client_iova, mem_property, flags, lazy_vma, name);
}

#include "tu_device_slice.inc"
#undef usleep

static_assert(sizeof(struct vk_darwin_sync) <= offsetof(struct vk_sync_timeline_point, fence_storage) +
                                                  sizeof(((struct vk_sync_timeline_point *)0)->fence_storage) -
                                                  offsetof(struct vk_sync_timeline_point, sync),
              "timeline point inline sync storage");

static inline struct vk_darwin_sync *point_darwin_sync(struct vk_sync_timeline_point *pt) {
   return container_of(&pt->sync, struct vk_darwin_sync, vk);
}

static VkResult mock_timeline_wait_orig(struct vk_device *_dev, struct vk_sync *sync, uint64_t wait_value,
                                        enum vk_sync_wait_flags flags, uint64_t abs_timeout_ns) {
   if (wait_value == 0)
      return VK_SUCCESS;
   struct vk_sync_timeline *tl = vk_sync_as_timeline(sync);
   if (!tl) {
      auto *ds = container_of(sync, struct vk_darwin_sync, vk);
      return vk_darwin_sync_wait(_dev, &ds->vk, 0, flags, abs_timeout_ns);
   }
   struct vk_sync_timeline_state *st = tl->state;
   mtx_lock(&st->mutex);
   if (st->highest_past >= wait_value) {
      mtx_unlock(&st->mutex);
      return VK_SUCCESS;
   }
   if ((flags & VK_SYNC_WAIT_PENDING) && st->highest_pending >= wait_value) {
      mtx_unlock(&st->mutex);
      return VK_SUCCESS;
   }
   while (st->highest_past < wait_value) {
      if (st->highest_pending < wait_value || st->pending_points.next == &st->pending_points) {
         mtx_unlock(&st->mutex);
         return VK_TIMEOUT;
      }
      auto *head = container_of(st->pending_points.next, struct vk_sync_timeline_point, link);
      struct vk_darwin_sync *ds = point_darwin_sync(head);
      mtx_unlock(&st->mutex);

      VkResult r = vk_darwin_sync_wait(_dev, &ds->vk, 0, flags, abs_timeout_ns);
      if (r != VK_SUCCESS)
         return r;

      mtx_lock(&st->mutex);
      if (st->pending_points.next == &head->link) {
         if (head->value > st->highest_past)
            st->highest_past = head->value;
         list_del(&head->link);
      }
   }
   mtx_unlock(&st->mutex);
   return VK_SUCCESS;
}

static void stop_watcher_if_started(struct tu_device &dev, struct darwin_retire_state &retire) {
   pthread_mutex_lock(&dev.submit_mutex);
   bool started = retire.fence_watcher_started;
   retire.fence_watcher_stop = true;
   pthread_cond_broadcast(&retire.fence_watcher_cond);
   pthread_mutex_unlock(&dev.submit_mutex);
   if (started) {
      pthread_join(retire.fence_watcher_thread, nullptr);
      retire.fence_watcher_started = false;
   }
}

static void reset_test_env(struct tu_device &dev, struct tu_physical_device &pdev,
                           struct vk_memory_budget &budget, struct darwin_retire_state &retire,
                           struct tu_queue &queue) {
   stop_watcher_if_started(dev, retire);
   free(retire.entries);
   free(retire.cache);
   reset_mock();
   darwin_timeline_wait_orig = mock_timeline_wait_orig;
   dev = tu_device{};
   pdev = tu_physical_device{};
   budget = vk_memory_budget{};
   retire = darwin_retire_state{};
   pthread_mutex_init(&retire.lock, nullptr);
   pthread_cond_init(&retire.fence_watcher_cond, nullptr);
   pdev.memory_budget = &budget;
   pdev.heap.size = 1ull << 30;
   pdev.va_start = 0x10000000ull;
   pdev.va_size = 1ull << 30;
   pdev.max_bo_size = 256ull << 20;
   dev.physical_device = &pdev;
   dev.darwin_retire = &retire;
   retire.dev = &dev;
   retire.fence_watcher_dev = &dev;
   queue = tu_queue{};
   queue.device = &dev;
   dev.queues[0] = &queue;
   dev.queue_count[0] = 1;
   dw.conn = 1;
   dw.open = true;
   dw.users = 1;
   pthread_mutex_init(&dw.lock, nullptr);
   free(dw.queues);
   dw.queues = nullptr;
   dw.queue_count = 0;
   dw.queue_capacity = 0;
   dw.last_fence = 0;
   dw.submitted = 0;
   dw.inflight_count = 0;
   assert(darwin_submitqueue_new(&dev, &queue) == 0);
   dw.info.va_start = 0x10000000ull;
   dw.info.va_size = 1ull << 30;
   dw.params.max_bo_bytes = 256ull << 20;
   dw.params.flags = NativeAdrenoParamsHostImport | NativeAdrenoParamsOwnedCoherent;
   darwin_conn_va = {};
   memset(darwin_devices, 0, sizeof(darwin_devices));
   darwin_devices[0] = &retire;
   memset(g_bo_slots, 0, sizeof(g_bo_slots));
}

static inline uint32_t darwin_read_queue_fence(const struct tu_queue *q) {
   return (uint32_t)p_atomic_read(&q->fence);
}

int main() {
   struct tu_device dev{};
   struct tu_physical_device pdev{};
   struct vk_memory_budget budget{};
   struct darwin_retire_state retire{};
   struct tu_queue queue{};

   /* 1. dw_call_native rejects short replies as kIOReturnIOError */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.force_short_reply = true;
   NativeAdrenoAbiSubmitReply rep{};
   assert(dw_call_native(NativeAdrenoMethodSubmit, nullptr, 0, &rep, sizeof(rep)) == kIOReturnIOError);

   /* 2. dw_connection_failed loses device across BoAlloc, BoImport, BoMap, BoCpuMap */
   for (kern_return_t err : {kIOReturnNotResponding, kIOReturnNoDevice, kIOReturnIOError, kIOReturnNotReady}) {
      reset_test_env(dev, pdev, budget, retire, queue);
      g_mock.bo_alloc_kr = err;
      struct tu_bo *bo = nullptr;
      assert(darwin_bo_init(&dev, nullptr, &bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "t") == VK_ERROR_DEVICE_LOST);
      assert(vk_device_is_lost(&dev.vk));

      reset_test_env(dev, pdev, budget, retire, queue);
      g_mock.bo_import_kr = err;
      assert(darwin_bo_init_host(&dev, &bo, (void *)0x1000, 4096) == VK_ERROR_DEVICE_LOST);
      assert(vk_device_is_lost(&dev.vk));

      reset_test_env(dev, pdev, budget, retire, queue);
      g_mock.bo_map_sequence = {err, KERN_SUCCESS};
      assert(darwin_bo_init(&dev, nullptr, &bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "t") == VK_ERROR_DEVICE_LOST);
      assert(g_mock.bo_map_calls == 1);
      assert(g_mock.bo_free_calls == 1);
      assert(g_usleep_calls == 0);
      assert(retire.cache_stats.retries == 0);

      reset_test_env(dev, pdev, budget, retire, queue);
      g_mock.bo_map_sequence = {err, KERN_SUCCESS};
      assert(darwin_bo_init_host(&dev, &bo, (void *)0x2000, 4096) == VK_ERROR_DEVICE_LOST);
      assert(g_mock.bo_map_calls == 1);
      assert(g_usleep_calls == 0);

      reset_test_env(dev, pdev, budget, retire, queue);
      struct tu_bo dummy_bo{};
      dummy_bo.darwin_handle = 1;
      dummy_bo.size = 4096;
      g_mock.bo_cpu_map_kr = err;
      assert(darwin_bo_map(&dev, &dummy_bo, nullptr) == VK_ERROR_DEVICE_LOST);
   }

   /* 3. BoCpuMap token==0 & IOConnectMapMemory64 short-map cleanup order */
   reset_test_env(dev, pdev, budget, retire, queue);
   struct tu_bo map_bo{};
   map_bo.darwin_handle = 1;
   map_bo.size = 8192;
   g_mock.bo_cpu_map_token = 0;
   assert(darwin_bo_map(&dev, &map_bo, nullptr) == VK_ERROR_DEVICE_LOST);

   reset_test_env(dev, pdev, budget, retire, queue);
   map_bo = tu_bo{};
   map_bo.darwin_handle = 1;
   map_bo.size = 8192;
   g_mock.bo_cpu_map_token = 99;
   g_mock.map_mem64_kr = KERN_SUCCESS;
   g_mock.map_mem64_addr = 0x40000000ull;
   g_mock.map_mem64_len = 4096;
   assert(darwin_bo_map(&dev, &map_bo, nullptr) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(!vk_device_is_lost(&dev.vk));
   assert(g_mock.cleanup_order.size() == 2);
   assert(g_mock.cleanup_order[0] == "IOConnectUnmapMemory64");
   assert(g_mock.cleanup_order[1] == "BoCpuUnmap");

   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.map_mem64_len = 4096;
   g_mock.unmap_mem64_kr = kIOReturnIOError;
   assert(darwin_bo_map(&dev, &map_bo, nullptr) == VK_ERROR_DEVICE_LOST);

   /* 4. tu_add_to_heap ("heap"): wait-free CAS, zero capacity retry, zero sleep, zero notify_post */
   reset_test_env(dev, pdev, budget, retire, queue);
   pdev.heap.size = 65536;
   budget.heap_used[0] = 61440;
   struct tu_bo *over_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &over_bo, 8192, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "heap-over") == VK_SUCCESS);
   assert(tu_add_to_heap(&dev, over_bo) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
   assert(g_usleep_calls == 0);
   assert(p_atomic_read(&retire.cache_stats.reclaims_asked) == 0);
   assert(retire.cache_stats.retries == 0);
   assert(budget.heap_used[0] == 61440);

   struct tu_bo *fit_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &fit_bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "heap-fit") == VK_SUCCESS);
   assert(tu_add_to_heap(&dev, fit_bo) == VK_SUCCESS);
   assert(budget.heap_used[0] == 65536);

   /* 5. Staged deterministic capacity recovery without 1s cooldown lockout */
   /* 5a. Steady-state "alloc" & "map" (NoResources) reclaim local cache in 0ms with 0 usleep & 0 notify_post */
   reset_test_env(dev, pdev, budget, retire, queue);
   struct tu_bo *seed_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &seed_bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "seed") == VK_SUCCESS);
   darwin_bo_finish(&dev, seed_bo);
   assert(retire.cache_count == 1);

   g_mock.bo_alloc_kr = kIOReturnNoMemory;
   g_mock.bo_free_restores_alloc = true;
   struct tu_bo *recovered_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &recovered_bo, 4096, 0, 0, 0, TU_BO_ALLOC_REPLAYABLE, nullptr, "alloc-local") == VK_SUCCESS);
   assert(g_usleep_calls == 0);
   assert(p_atomic_read(&retire.cache_stats.reclaims_asked) == 0);
   assert(retire.cache_stats.retries == 1);
   assert(retire.cache_stats.retry_wins == 1);

   reset_test_env(dev, pdev, budget, retire, queue);
   assert(darwin_bo_init(&dev, nullptr, &seed_bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "seed-map") == VK_SUCCESS);
   darwin_bo_finish(&dev, seed_bo);
   g_mock.bo_map_sequence = {kIOReturnNoResources, KERN_SUCCESS};
   struct tu_bo *map_rec_bo = nullptr;
   assert(darwin_bo_init_host(&dev, &map_rec_bo, (void *)0x3000, 4096) == VK_SUCCESS);
   assert(g_usleep_calls == 0);
   assert(p_atomic_read(&retire.cache_stats.reclaims_asked) == 0);

   /* 5b. Multi-device process drain + synchronous WaitFence retirement on "iova"/"sparse-iova" & "alloc" */
   reset_test_env(dev, pdev, budget, retire, queue);
   struct tu_device peer_dev{};
   struct darwin_retire_state peer_retire{};
   pthread_mutex_init(&peer_retire.lock, nullptr);
   peer_dev.physical_device = &pdev;
   peer_dev.darwin_retire = &peer_retire;
   peer_retire.dev = &peer_dev;
   darwin_devices[1] = &peer_retire;

   struct tu_bo *peer_inflight = nullptr;
   assert(darwin_bo_init(&peer_dev, nullptr, &peer_inflight, 16384, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "peer-in") == VK_SUCCESS);
   dw.last_fence = 55;
   dw.submitted = 1;
   g_mock.wait_fence_kr = kIOReturnTimeout;
   darwin_bo_finish(&peer_dev, peer_inflight);
   assert(peer_retire.count == 1 && peer_retire.cache_count == 0);

   g_mock.simulate_va_full = true;
   g_mock.bo_free_restores_va = true;
   g_mock.complete_fence_on_blocking_wait = 55;
   struct tu_sparse_vma vma{};
   uint64_t vma_iova = 0;
   assert(darwin_sparse_vma_init(&dev, nullptr, &vma, &vma_iova, TU_SPARSE_VMA_NONE, 16384, 0, 0) == VK_SUCCESS);
   assert(g_mock.wait_fence_last.load() == 55);
   assert(g_usleep_calls == 0);
   assert(p_atomic_read(&retire.cache_stats.reclaims_asked) == 0);
   darwin_devices[1] = nullptr;
   free(peer_retire.entries);
   free(peer_retire.cache);

   /* Empty cache & empty retire on "iova": immediate OOM with 0 usleep and 0 notify_post */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.simulate_va_full = true;
   struct tu_bo *fail_va_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &fail_va_bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "va-oom") == VK_ERROR_OUT_OF_DEVICE_MEMORY);
   assert(g_usleep_calls == 0);
   assert(p_atomic_read(&retire.cache_stats.reclaims_asked) == 0);

   /* "alloc" Tier 2 waits on local in-flight retirement fence before peer notification */
   reset_test_env(dev, pdev, budget, retire, queue);
   struct tu_bo *pending_alloc_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &pending_alloc_bo, 8192, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "pend-alloc") == VK_SUCCESS);
   dw.last_fence = 77;
   dw.submitted = 1;
   g_mock.wait_fence_kr = kIOReturnTimeout;
   darwin_bo_finish(&dev, pending_alloc_bo);
   g_mock.bo_alloc_kr = kIOReturnNoMemory;
   g_mock.bo_free_restores_alloc = true;
   g_mock.complete_fence_on_blocking_wait = 77;
   struct tu_bo *after_fence_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &after_fence_bo, 8192, 0, 0, 0, TU_BO_ALLOC_REPLAYABLE, nullptr, "alloc-tier2") == VK_SUCCESS);
   assert(g_mock.wait_fence_last.load() == 77);
   assert(g_usleep_calls == 0);
   assert(p_atomic_read(&retire.cache_stats.reclaims_asked) == 0);

   /* 5c. No 1s global cooldown lockout + failure latch & tu_darwin_capacity_counts */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.bo_alloc_kr = kIOReturnNoMemory;
   struct tu_bo *huge_fail = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &huge_fail, 64ull << 20, 0, 0, 0, TU_BO_ALLOC_REPLAYABLE, nullptr, "huge-fail") == VK_ERROR_OUT_OF_DEVICE_MEMORY);
   assert(g_usleep_calls == 3);
   assert(p_atomic_read(&retire.cache_stats.reclaims_asked) >= 1);

   advance_fake_now_ns(1000000ull); /* 1 ms later: must NOT be locked out */
   g_usleep_calls = 0;
   g_on_usleep_hook = [](unsigned int) { g_mock.bo_alloc_kr = KERN_SUCCESS; };
   struct tu_bo *small_cs = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &small_cs, 4096, 0, 0, 0, TU_BO_ALLOC_REPLAYABLE, nullptr, "small-cs") == VK_SUCCESS);
   assert(g_usleep_calls == 1);

   retire.failure = VK_ERROR_DEVICE_LOST;
   assert(darwin_capacity_retry_staged(&dev, "alloc", 4096, 0, nullptr) == false);
   assert(tu_darwin_capacity_result(&dev, VK_ERROR_OUT_OF_DEVICE_MEMORY) == VK_ERROR_DEVICE_LOST);
   retire.failure = VK_SUCCESS;
   uint64_t counts[14] = {};
   assert(tu_darwin_capacity_counts(counts));
   assert(counts[5] == pdev.heap.size);
   assert(counts[13] == 1);

   /* 6. dw_close_connection drains multi-node rb_tree cleanly (ASan check) */
   reset_test_env(dev, pdev, budget, retire, queue);
   for (uint64_t addr = 0x10000; addr <= 0x80000; addr += 0x10000) {
      auto *h = (struct darwin_va_hole *)calloc(1, sizeof(struct darwin_va_hole));
      h->start = addr;
      h->size = 0x4000;
      rb_tree_insert(&darwin_conn_va.address, &h->by_address, darwin_va_cmp_address);
      rb_tree_insert(&darwin_conn_va.size, &h->by_size, darwin_va_cmp_size);
      darwin_conn_va.holes++;
   }
   dw_close_connection();
   assert(darwin_conn_va.holes == 0);
   assert(rb_tree_first(&darwin_conn_va.address) == nullptr);

   /* 7. Fence validation, rollover preservation, and > 2^31 shared ring aging */
   reset_test_env(dev, pdev, budget, retire, queue);
   assert(darwin_queue_wait_fence(&queue, 0, 1000) == VK_SUCCESS);
   assert(g_mock.wait_fence_calls.load() == 0);
   dw.submitted = 1;
   p_atomic_set(&queue.fence, 42);
   assert(darwin_queue_wait_fence(&queue, 42, UINT64_MAX - 10) == VK_SUCCESS);
   assert(g_mock.wait_fence_calls.load() == 1 && g_mock.wait_fence_last.load() == 42);
   assert(darwin_read_queue_fence(&queue) == 0);

   assert(darwin_submitqueue_new(&dev, &queue) == 0 && queue.fence == 0);

   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.submit_reply_fence = 0;
   NativeAdrenoAbiSubmitBuffer sbuf{1, 0x1000, 4};
   uint32_t out_fence = 0;
   assert(darwin_submit_chunk(&queue, &sbuf, 1, &out_fence) == VK_ERROR_DEVICE_LOST);

   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.submit_reply_fence = (uint64_t)UINT32_MAX + 1;
   assert(darwin_submit_chunk(&queue, &sbuf, 1, &out_fence) == VK_ERROR_DEVICE_LOST);

   /* High-bit fence preservation on submit and empty submit */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.submit_reply_fence = 0x80000001u;
   NativeAdrenoAbiSubmitBuffer cmds[1] = {{1, 0x2000, 8}};
   uint8_t starts[1] = {1};
   struct tu_darwin_queue_submit submit{};
   submit.commands = {cmds, sizeof(cmds)};
   submit.starts = {starts, sizeof(starts)};
   struct vk_darwin_sync sig{};
   vk_darwin_sync_init(&dev.vk, &sig.vk, 0);
   struct vk_sync_signal sig_desc{&sig.vk, 0};
   assert(darwin_queue_submit(&queue, &submit, nullptr, 0, &sig_desc, 1, nullptr) == VK_SUCCESS);
   assert(darwin_read_queue_fence(&queue) == 0x80000001u);
   assert(p_atomic_read(&sig.fence) == 0x80000001u);

   p_atomic_set(&queue.fence, (int)UINT32_MAX);
   struct tu_darwin_queue_submit empty_submit{};
   struct vk_darwin_sync sig2{};
   vk_darwin_sync_init(&dev.vk, &sig2.vk, 0);
   struct vk_sync_signal sig2_desc{&sig2.vk, 0};
   assert(darwin_queue_submit(&queue, &empty_submit, nullptr, 0, &sig2_desc, 1, nullptr) == VK_SUCCESS);
   assert(p_atomic_read(&sig2.fence) == UINT32_MAX);

   struct vk_darwin_sync sig2_moved{};
   vk_darwin_sync_init(&dev.vk, &sig2_moved.vk, 0);
   assert(vk_darwin_sync_move(&dev.vk, &sig2_moved.vk, &sig2.vk) == VK_SUCCESS);
   assert(p_atomic_read(&sig2_moved.fence) == UINT32_MAX);
   assert(p_atomic_read(&sig2.fence) == 0);
   assert(vk_darwin_sync_reset(&dev.vk, &sig2_moved.vk) == VK_SUCCESS);
   assert(p_atomic_read(&sig2_moved.fence) == 0);
   vk_darwin_timeline_notify(&dev.vk);

   /* 7a. vk_darwin_timeline_wait_many resets stale > 2^31 fence_watcher_done instead of 100% CPU spinning */
   reset_test_env(dev, pdev, budget, retire, queue);
   __atomic_store_n(&g_use_real_clock, true, __ATOMIC_RELAXED);
   g_mock.use_kernel_ring_model = true;
   g_mock.ring_issued.store(0x180000020ull, std::memory_order_release);
   g_mock.ring_completed.store(0x8000001fu, std::memory_order_release);
   dw.submitted = 1;
   retire.fence_watcher_has_done = true;
   retire.fence_watcher_done = 0x00000010u;

   struct vk_sync_timeline_state tl_unsub_st{}, tl_gpu_st{};
   pthread_mutex_init(&tl_unsub_st.mutex, nullptr);
   pthread_mutex_init(&tl_gpu_st.mutex, nullptr);
   list_inithead(&tl_unsub_st.pending_points);
   list_inithead(&tl_gpu_st.pending_points);
   tl_gpu_st.highest_pending = 1;

   struct vk_sync_timeline_point gpu_pt{};
   gpu_pt.value = 1;
   vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&gpu_pt)->vk, 0);
   p_atomic_set(&point_darwin_sync(&gpu_pt)->fence, (uint64_t)0x80000020u);
   list_addtail(&gpu_pt.link, &tl_gpu_st.pending_points);

   struct vk_sync_timeline tl_unsub{}, tl_gpu{};
   tl_unsub.sync.is_timeline = true;
   tl_unsub.state = &tl_unsub_st;
   tl_gpu.sync.is_timeline = true;
   tl_gpu.state = &tl_gpu_st;

   std::thread completer([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      g_mock.ring_completed.store(0x80000020u, std::memory_order_release);
   });
   struct vk_sync_wait tl_waits[2] = {{&tl_unsub.sync, 1}, {&tl_gpu.sync, 1}};
   assert(vk_darwin_timeline_wait_many(&dev.vk, 2, tl_waits, VK_SYNC_WAIT_ANY,
                                       os_time_get_nano() + 1000000000ull) == VK_SUCCESS);
   completer.join();
   assert(g_mock.wait_fence_calls.load() < 50);
   assert(retire.fence_watcher_done == 0x80000020u);
   stop_watcher_if_started(dev, retire);

   /* 7b. Waiting seals vk_darwin_sync to DARWIN_SYNC_SIGNALED and zeroes dw.last_fence & queue.fence */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.use_kernel_ring_model = true;
   g_mock.ring_issued.store(9, std::memory_order_release);
   g_mock.ring_completed.store(10, std::memory_order_release);

   struct vk_darwin_sync fence_sync{};
   vk_darwin_sync_init(&dev.vk, &fence_sync.vk, 0);
   struct vk_sync_signal fence_sig_desc{&fence_sync.vk, 0};
   assert(darwin_queue_submit(&queue, &submit, nullptr, 0, &fence_sig_desc, 1, nullptr) == VK_SUCCESS);
   assert(p_atomic_read(&fence_sync.fence) == 10u);
   assert(dw.last_fence == 10u);
   assert(darwin_read_queue_fence(&queue) == 10u);

   assert(darwin_sync_wait(&dev, &fence_sync, UINT64_MAX) == VK_SUCCESS);
   assert(p_atomic_read(&fence_sync.fence) == DARWIN_SYNC_SIGNALED);
   assert(dw.last_fence == 0u);
   assert(darwin_read_queue_fence(&queue) == 0u);

   g_mock.ring_issued.store(10ull + 0x80000200ull, std::memory_order_release);
   g_mock.ring_completed.store((uint32_t)(10ull + 0x80000200ull), std::memory_order_release);
   assert(!mock_kernel_issued_fence(10u));
   assert(darwin_sync_wait(&dev, &fence_sync, 0) == VK_SUCCESS);
   assert(!vk_device_is_lost(&dev.vk));

   /* 7c. Fire-and-forget idle background process: unwaited watermarks aged > 2^31 */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.use_kernel_ring_model = true;
   g_mock.ring_issued.store(14, std::memory_order_release);
   g_mock.ring_completed.store(14, std::memory_order_release);

   struct tu_bo *idle_bo = nullptr;
   assert(darwin_bo_init(&dev, nullptr, &idle_bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "idle-bo") == VK_SUCCESS);

   struct vk_darwin_sync unwaited_fence{};
   vk_darwin_sync_init(&dev.vk, &unwaited_fence.vk, 0);
   struct vk_sync_signal unwaited_sig{&unwaited_fence.vk, 0};
   assert(darwin_queue_submit(&queue, &submit, nullptr, 0, &unwaited_sig, 1, nullptr) == VK_SUCCESS);
   assert(dw.last_fence == 15u);
   assert(darwin_read_queue_fence(&queue) == 15u);
   assert(p_atomic_read(&unwaited_fence.fence) == 15u);

   struct vk_sync_timeline_state aged_tl_st{};
   pthread_mutex_init(&aged_tl_st.mutex, nullptr);
   list_inithead(&aged_tl_st.pending_points);
   aged_tl_st.highest_pending = 1;
   struct vk_sync_timeline_point aged_pt{};
   aged_pt.value = 1;
   vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&aged_pt)->vk, 0);
   p_atomic_set(&point_darwin_sync(&aged_pt)->fence, (uint64_t)15u);
   list_addtail(&aged_pt.link, &aged_tl_st.pending_points);
   struct vk_sync_timeline aged_tl{};
   aged_tl.sync.is_timeline = true;
   aged_tl.state = &aged_tl_st;

   g_mock.ring_issued.store(15ull + 0x80000500ull, std::memory_order_release);
   g_mock.ring_completed.store((uint32_t)(15ull + 0x80000500ull), std::memory_order_release);
   assert(!mock_kernel_issued_fence(15u));

   darwin_bo_finish(&dev, idle_bo);
   assert(!vk_device_is_lost(&dev.vk));
   assert(retire.failure == VK_SUCCESS);
   assert(dw.last_fence == 0u);

   struct vk_darwin_sync idle_sync{};
   vk_darwin_sync_init(&dev.vk, &idle_sync.vk, 0);
   struct vk_sync_signal idle_sig{&idle_sync.vk, 0};
   assert(darwin_queue_submit(&queue, &empty_submit, nullptr, 0, &idle_sig, 1, nullptr) == VK_SUCCESS);
   assert(darwin_sync_wait(&dev, &idle_sync, UINT64_MAX) == VK_SUCCESS);
   assert(darwin_wait_idle(&dev) == VK_SUCCESS);
   assert(darwin_queue_wait_fence(&queue, 15u, 1000) == VK_SUCCESS);
   assert(darwin_read_queue_fence(&queue) == 0u);
   assert(!vk_device_is_lost(&dev.vk));

   assert(darwin_sync_wait(&dev, &unwaited_fence, 0) == VK_SUCCESS);
   assert(p_atomic_read(&unwaited_fence.fence) == DARWIN_SYNC_SIGNALED);
   assert(!vk_device_is_lost(&dev.vk));

   struct vk_sync_wait aged_waits[2] = {{&aged_tl.sync, 1}, {&aged_tl.sync, 1}};
   assert(vk_darwin_timeline_wait_many(&dev.vk, 2, aged_waits, VK_SYNC_WAIT_ANY, UINT64_MAX) == VK_SUCCESS);
   assert(aged_tl_st.highest_past == 1);
   assert(!vk_device_is_lost(&dev.vk));

   /* Faulted GPU during sleep must still report VK_ERROR_DEVICE_LOST on BadArgument */
   g_mock.status_faults = 1;
   struct vk_darwin_sync faulted_fence{};
   vk_darwin_sync_init(&dev.vk, &faulted_fence.vk, 0);
   p_atomic_set(&faulted_fence.fence, (uint64_t)15u);
   assert(darwin_sync_wait(&dev, &faulted_fence, 0) == VK_ERROR_DEVICE_LOST);
   assert(vk_device_is_lost(&dev.vk));

   /* 8. Lost device wakes/exits BOTH infinite and finite long waits (<= 100ms slice) */
   reset_test_env(dev, pdev, budget, retire, queue);
   __atomic_store_n(&g_use_real_clock, true, __ATOMIC_RELAXED);
   struct vk_darwin_sync pending{};
   vk_darwin_sync_init(&dev.vk, &pending.vk, 0);
   std::thread loser([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      vk_device_set_lost(&dev.vk, "test lost");
   });
   assert(darwin_sync_wait(&dev, &pending, UINT64_MAX) == VK_ERROR_DEVICE_LOST);
   loser.join();

   reset_test_env(dev, pdev, budget, retire, queue);
   __atomic_store_n(&g_use_real_clock, true, __ATOMIC_RELAXED);
   struct vk_sync_timeline_state st_a{}, st_b{};
   pthread_mutex_init(&st_a.mutex, nullptr);
   pthread_mutex_init(&st_b.mutex, nullptr);
   list_inithead(&st_a.pending_points);
   list_inithead(&st_b.pending_points);
   struct vk_sync_timeline tl_a{}, tl_b{};
   tl_a.sync.is_timeline = true;
   tl_a.state = &st_a;
   tl_b.sync.is_timeline = true;
   tl_b.state = &st_b;

   auto t0 = std::chrono::steady_clock::now();
   std::thread finite_loser([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      vk_device_set_lost(&dev.vk, "finite-wait lost");
   });
   struct vk_sync_wait finite_waits[2] = {{&tl_a.sync, 1}, {&tl_b.sync, 1}};
   uint64_t finite_30s = os_time_get_nano() + 30ull * 1000000000ull;
   assert(vk_darwin_timeline_wait_many(&dev.vk, 2, finite_waits, VK_SYNC_WAIT_ANY, finite_30s) == VK_ERROR_DEVICE_LOST);
   finite_loser.join();
   auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
   assert(elapsed_ms < 500);

   reset_test_env(dev, pdev, budget, retire, queue);
   struct vk_darwin_sync pending_a{}, pending_b{};
   vk_darwin_sync_init(&dev.vk, &pending_a.vk, 0);
   vk_darwin_sync_init(&dev.vk, &pending_b.vk, 0);
   p_atomic_set(&pending_b.fence, 12u);
   g_mock.wait_fence_kr = kIOReturnNoDevice;
   struct vk_sync_wait waits[2] = {{&pending_a.vk, 0}, {&pending_b.vk, 0}};
   assert(vk_darwin_sync_wait_many(&dev.vk, 2, waits, VK_SYNC_WAIT_ANY, UINT64_MAX) == VK_ERROR_DEVICE_LOST);

   /* 9. Concurrent tu_allocate_lazy_memory acquire/release initialization */
   reset_test_env(dev, pdev, budget, retire, queue);
   struct tu_device_memory lazy_mem{};
   lazy_mem.lazy = true;
   lazy_mem.size = 4096;
   lazy_mem.vk.size = 4096;
   lazy_mem.lazy_vma.msm.iova = 0x30000000ull;
   lazy_mem.lazy_vma.msm.size = 4096;
   pthread_mutex_init(&lazy_mem.lazy_mutex, nullptr);

   std::vector<std::thread> workers;
   for (int i = 0; i < 4; ++i) {
      workers.emplace_back([&]() {
         assert(tu_allocate_lazy_memory(&dev, &lazy_mem) == VK_SUCCESS);
         assert(lazy_mem.bo != nullptr);
      });
   }
   for (auto &w : workers)
      w.join();
   assert(p_atomic_read(&lazy_mem.lazy_initialized) == true);
   assert(budget.heap_used[0] == 4096);

   /* 10. R3 regressions: queue teardown UAF, sticky GPU fault status, wrap-preemption safety, mixed aged WAIT_ANY */
   /* 10a. tu_DestroyDevice frees tu_queue after darwin_submitqueue_close BEFORE darwin_device_finish + concurrent drain */
   reset_test_env(dev, pdev, budget, retire, queue);
   dw.users = 2; /* keep connection shared across devices so darwin_device_finish runs darwin_release_all */
   g_mock.use_kernel_ring_model = true;
   g_mock.ring_issued.store(25ull, std::memory_order_release);
   g_mock.ring_completed.store(24u, std::memory_order_release);
   dw.last_fence = 25u;
   dw.submitted = 1;
   p_atomic_set(&queue.fence, 25);

   struct tu_device dying_dev{};
   dying_dev.physical_device = &pdev;
   auto *dying_retire = (struct darwin_retire_state *)calloc(1, sizeof(struct darwin_retire_state));
   pthread_mutex_init(&dying_retire->lock, nullptr);
   pthread_cond_init(&dying_retire->fence_watcher_cond, nullptr);
   dying_retire->dev = &dying_dev;
   dying_retire->fence_watcher_dev = &dying_dev;
   dying_retire->trim_timer = (dispatch_source_t)0x1;
   dying_dev.darwin_retire = dying_retire;
   darwin_devices[1] = dying_retire;

   auto *heap_q = (struct tu_queue *)calloc(1, sizeof(struct tu_queue));
   heap_q->device = &dying_dev;
   assert(darwin_submitqueue_new(&dying_dev, heap_q) == 0);
   p_atomic_set(&heap_q->fence, 25);
   auto *emulated_q = (struct tu_queue *)calloc(1, sizeof(struct tu_queue));
   emulated_q->device = &dying_dev;
   emulated_q->fence = -1; /* emulate_second_queue skips submitqueue_new/close */
   dying_dev.queues[0] = heap_q;
   dying_dev.queue_count[0] = 1;
   dying_dev.queues[1] = emulated_q;
   dying_dev.queue_count[1] = 1;

   struct tu_bo *dying_bo = nullptr;
   assert(darwin_bo_init(&dying_dev, nullptr, &dying_bo, 4096, 0, 0, 0, TU_BO_ALLOC_NO_FLAGS, nullptr, "dying-bo") == VK_SUCCESS);
   darwin_bo_finish(&dying_dev, dying_bo);
   assert(dying_retire->count == 1);

   /* Exact tu_DestroyDevice order: close real submitqueue, vk_free queue arrays leaving dangling pointers, then device_finish */
   darwin_submitqueue_close(&dying_dev, heap_q);
   free(heap_q);
   free(emulated_q);
   g_mock.ring_completed.store(25u, std::memory_order_release);

   std::thread concurrent_drain([&]() {
      bool reclaimed = false;
      assert(darwin_drain_local_caches(&dev, &retire, &reclaimed) == VK_SUCCESS);
   });
   darwin_device_finish(&dying_dev);
   concurrent_drain.join();
   assert(dying_dev.darwin_retire == nullptr);
   assert(darwin_devices[1] == nullptr);
   assert(darwin_read_queue_fence(&queue) == 0u); /* sibling live queue watermark cleared safely */

   /* 10b. Secondary and concurrent BadArgument after GPU fault must consistently return VK_ERROR_DEVICE_LOST */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.use_kernel_ring_model = true;
   g_mock.ring_issued.store(15ull + 0x80000100ull, std::memory_order_release);
   g_mock.ring_completed.store((uint32_t)(15ull + 0x80000100ull), std::memory_order_release);
   dw.submitted = 1;
   g_mock.status_faults = 1;
   assert(dw_wait_fence_raw(&dev, 15u, 0) == VK_ERROR_DEVICE_LOST);
   assert(dev.fault_count == 0);
   assert(dw_wait_fence_raw(&dev, 15u, 0) == VK_ERROR_DEVICE_LOST);
   std::vector<std::thread> fault_waiters;
   for (int i = 0; i < 4; ++i) {
      fault_waiters.emplace_back([&]() {
         assert(dw_wait_fence_raw(&dev, 15u, 0) == VK_ERROR_DEVICE_LOST);
         assert(darwin_device_check_status(&dev) == VK_ERROR_DEVICE_LOST);
      });
   }
   for (auto &t : fault_waiters)
      t.join();

   /* 10c. Preemption after WaitFence KERN_SUCCESS while concurrent thread submits > 2^31 live fence */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.use_kernel_ring_model = true;
   g_mock.ring_issued.store(0x7ffffffaull, std::memory_order_release);
   g_mock.ring_completed.store(0x0000000fu, std::memory_order_release);
   static struct tu_queue *s_preempt_queue = nullptr;
   s_preempt_queue = &queue;
   g_mock.after_wait_fence_hook = [](uint32_t waited) {
      if (waited == 0x0000000fu) {
         pthread_mutex_lock(&dw.lock);
         darwin_note_fence(0x80000015u);
         pthread_mutex_unlock(&dw.lock);
         p_atomic_set(&s_preempt_queue->fence, (int)0x80000015u);
      }
   };
   assert(dw_wait_fence_raw(&dev, 0x0000000fu, 0) == VK_SUCCESS);
   g_mock.after_wait_fence_hook = nullptr;
   assert(p_atomic_read(&dw.last_fence) == 0x80000015u);
   assert(dw.inflight_count == 1 && dw.inflight[0] == 0x80000015u);
   assert(darwin_read_queue_fence(&queue) == 0x80000015u);

   /* Proactive >= 2^30 ancient watermark pruning in darwin_note_fence */
   pthread_mutex_lock(&dw.lock);
   dw.inflight[0] = 0x00000010u;
   dw.inflight[1] = 0x5000001fu;
   dw.inflight_count = 2;
   p_atomic_set(&queue.fence, (int)0x00000010u);
   darwin_note_fence(0x50000020u);
   pthread_mutex_unlock(&dw.lock);
   assert(dw.inflight_count == 2 && dw.inflight[0] == 0x5000001fu && dw.inflight[1] == 0x50000020u);
   assert(darwin_read_queue_fence(&queue) == 0u);

   /* 10d. Mixed {aged(15), live(0x80000030)} WAIT_ANY across sync_wait_many & timeline_wait_many + multi-thread aged_seq */
   reset_test_env(dev, pdev, budget, retire, queue);
   g_mock.use_kernel_ring_model = true;
   g_mock.ring_issued.store(0x180000030ull, std::memory_order_release);
   g_mock.ring_completed.store(0x80000020u, std::memory_order_release); /* 0x80000030 in flight, 15 aged > 2^31 */
   dw.submitted = 1;

   for (int order = 0; order < 2; ++order) {
      struct vk_darwin_sync s_aged{}, s_live{};
      vk_darwin_sync_init(&dev.vk, &s_aged.vk, 0);
      vk_darwin_sync_init(&dev.vk, &s_live.vk, 0);
      p_atomic_set(&s_aged.fence, 15ull);
      p_atomic_set(&s_live.fence, 0x80000030ull);
      struct vk_sync_wait sw[2] = {
         {order == 0 ? &s_aged.vk : &s_live.vk, 0},
         {order == 0 ? &s_live.vk : &s_aged.vk, 0},
      };
      assert(vk_darwin_sync_wait_many(&dev.vk, 2, sw, VK_SYNC_WAIT_ANY,
                                      order == 0 ? 0 : UINT64_MAX) == VK_SUCCESS);
      assert(p_atomic_read(&s_aged.fence) == DARWIN_SYNC_SIGNALED);
      assert(p_atomic_read(&s_live.fence) == 0x80000030ull);
   }

   for (int order = 0; order < 2; ++order) {
      retire.fence_watcher_has_done = true;
      retire.fence_watcher_done = 0x80000020u;
      retire.fence_watcher_target = 0x80000030u;

      struct vk_sync_timeline_state st_aged{}, st_live{};
      pthread_mutex_init(&st_aged.mutex, nullptr);
      pthread_mutex_init(&st_live.mutex, nullptr);
      list_inithead(&st_aged.pending_points);
      list_inithead(&st_live.pending_points);
      st_aged.highest_pending = 1;
      st_live.highest_pending = 1;

      struct vk_sync_timeline_point pt_aged{}, pt_live{};
      pt_aged.value = 1;
      vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&pt_aged)->vk, 0);
      p_atomic_set(&point_darwin_sync(&pt_aged)->fence, 15ull);
      list_addtail(&pt_aged.link, &st_aged.pending_points);

      pt_live.value = 1;
      vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&pt_live)->vk, 0);
      p_atomic_set(&point_darwin_sync(&pt_live)->fence, 0x80000030ull);
      list_addtail(&pt_live.link, &st_live.pending_points);

      struct vk_sync_timeline tl_aged_mix{}, tl_live_mix{};
      tl_aged_mix.sync.is_timeline = true;
      tl_aged_mix.state = &st_aged;
      tl_live_mix.sync.is_timeline = true;
      tl_live_mix.state = &st_live;

      struct vk_sync_wait tw[2] = {
         {order == 0 ? &tl_aged_mix.sync : &tl_live_mix.sync, 1},
         {order == 0 ? &tl_live_mix.sync : &tl_aged_mix.sync, 1},
      };
      assert(vk_darwin_timeline_wait_many(&dev.vk, 2, tw, VK_SYNC_WAIT_ANY,
                                          order == 0 ? 0 : UINT64_MAX) == VK_SUCCESS);
      assert(st_aged.highest_past == 1);
      assert(st_live.highest_past == 0);
   }

   /* Single timeline with [pt1(val=1, aged=15), pt2(val=2, live=0x80000030)] must retire pt1 and wait for pt2 */
   {
      struct vk_sync_timeline_state st_two{}, st_idle{};
      pthread_mutex_init(&st_two.mutex, nullptr);
      pthread_mutex_init(&st_idle.mutex, nullptr);
      list_inithead(&st_two.pending_points);
      list_inithead(&st_idle.pending_points);
      st_two.highest_pending = 2;
      struct vk_sync_timeline_point pt1{}, pt2{};
      pt1.value = 1;
      vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&pt1)->vk, 0);
      p_atomic_set(&point_darwin_sync(&pt1)->fence, 15ull);
      list_addtail(&pt1.link, &st_two.pending_points);
      pt2.value = 2;
      vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&pt2)->vk, 0);
      p_atomic_set(&point_darwin_sync(&pt2)->fence, 0x80000030ull);
      list_addtail(&pt2.link, &st_two.pending_points);
      struct vk_sync_timeline tl_two{}, tl_idle{};
      tl_two.sync.is_timeline = true;
      tl_two.state = &st_two;
      tl_idle.sync.is_timeline = true;
      tl_idle.state = &st_idle;
      struct vk_sync_wait tw2[2] = {{&tl_two.sync, 2}, {&tl_idle.sync, 1}};
      assert(vk_darwin_timeline_wait_many(&dev.vk, 2, tw2, VK_SYNC_WAIT_ANY, 0) == VK_TIMEOUT);
      assert(st_two.highest_past == 1);
   }

   /* Two concurrent timeline_wait_many waiters on distinct aged timelines both wake via fence_watcher_aged_seq */
   __atomic_store_n(&g_use_real_clock, true, __ATOMIC_RELAXED);
   retire.fence_watcher_has_done = false;
   retire.fence_watcher_done = 0;
   retire.fence_watcher_target = 0;
   uint64_t aged_seq_before = retire.fence_watcher_aged_seq;
   struct vk_sync_timeline_state st_aged_w1{}, st_aged_w2{}, st_never{};
   pthread_mutex_init(&st_aged_w1.mutex, nullptr);
   pthread_mutex_init(&st_aged_w2.mutex, nullptr);
   pthread_mutex_init(&st_never.mutex, nullptr);
   list_inithead(&st_aged_w1.pending_points);
   list_inithead(&st_aged_w2.pending_points);
   list_inithead(&st_never.pending_points);
   st_aged_w1.highest_pending = 1;
   st_aged_w2.highest_pending = 1;
   struct vk_sync_timeline_point pt_late_aged1{}, pt_late_aged2{};
   pt_late_aged1.value = 1;
   pt_late_aged2.value = 1;
   vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&pt_late_aged1)->vk, 0);
   vk_darwin_sync_init(&dev.vk, &point_darwin_sync(&pt_late_aged2)->vk, 0);
   list_addtail(&pt_late_aged1.link, &st_aged_w1.pending_points); /* starts unsubmitted (fence == 0) */
   list_addtail(&pt_late_aged2.link, &st_aged_w2.pending_points); /* starts unsubmitted (fence == 0) */
   struct vk_sync_timeline tl_aged_w1{}, tl_aged_w2{}, tl_never{};
   tl_aged_w1.sync.is_timeline = true;
   tl_aged_w1.state = &st_aged_w1;
   tl_aged_w2.sync.is_timeline = true;
   tl_aged_w2.state = &st_aged_w2;
   tl_never.sync.is_timeline = true;
   tl_never.state = &st_never;

   std::thread w1([&]() {
      struct vk_sync_wait w[2] = {{&tl_aged_w1.sync, 1}, {&tl_never.sync, 1}};
      assert(vk_darwin_timeline_wait_many(&dev.vk, 2, w, VK_SYNC_WAIT_ANY,
                                          os_time_get_nano() + 2000000000ull) == VK_SUCCESS);
   });
   std::thread w2([&]() {
      struct vk_sync_wait w[2] = {{&tl_never.sync, 1}, {&tl_aged_w2.sync, 1}};
      assert(vk_darwin_timeline_wait_many(&dev.vk, 2, w, VK_SYNC_WAIT_ANY,
                                          os_time_get_nano() + 2000000000ull) == VK_SUCCESS);
   });
   std::this_thread::sleep_for(std::chrono::milliseconds(25));
   p_atomic_set(&point_darwin_sync(&pt_late_aged1)->fence, 15ull);
   p_atomic_set(&point_darwin_sync(&pt_late_aged2)->fence, 16ull);
   vk_darwin_timeline_notify(&dev.vk);
   w1.join();
   w2.join();
   assert(st_aged_w1.highest_past == 1);
   assert(st_aged_w2.highest_past == 1);
   assert(retire.fence_watcher_aged_seq > aged_seq_before);

   stop_watcher_if_started(dev, retire);
   free(dw.queues);
   dw.queues = nullptr;
   dw.queue_count = dw.queue_capacity = 0;
   free(retire.entries);
   free(retire.cache);
   std::printf("PASS: turnip error-contract (staged capacity recovery, 2^31 ring aging, transport errors, sync lost exit, R3 concurrency)\n");
   return 0;
}
