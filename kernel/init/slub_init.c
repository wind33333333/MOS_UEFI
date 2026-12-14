#include "slub.h"
#include "printk.h"

/* 内部初始化原语与内置 9 档 kmalloc 缓存池声明（定义于 slub.c） */
extern boolean      slub_init_cache(const char *cache_name, kmem_cache_t *cache, uint32 object_size);
extern kmem_cache_t kmalloc_cache[KMALLOC_CACHE_SIZE];
extern const char  *kmalloc_name[KMALLOC_CACHE_SIZE];

/* =========================================================================
 * SLUB 子系统引导初始化（统一基于动态 alloc_percpu）
 * ========================================================================= */

/**
 * @brief 初始化 SLUB 分配器：格式化 9 档 kmalloc 通用池 (8 B ~ 2 KB)
 *
 * 调用前置条件：
 *   - Buddy 系统已就绪（pmm_mark_buddy_ready() 已执行）；
 *   - Per-CPU 子系统已完成静态区初始化（percpu_static_init() 已执行）。
 *
 * 9 档池的 cpu_slub 统一由 alloc_percpu(kmem_cache_cpu_t) 分配（总计仅 144 B/核，
 * 直接落入静态尾目录剩余空隙，零额外物理页开销）。
 */
void slub_init(void) {
    PR_INFO("[SLUB] Bootstrapping pure order-0 SLUB allocator (8B..2KB, >2KB via Buddy)...\n");

    /* 逐档格式化 8, 16, 32, 64, 128, 256, 512, 1K, 2K 通用池 */
    uint32 object_size = 8U;
    for (uint32 i = 0U; i < KMALLOC_CACHE_SIZE; i++) {
        if (!slub_init_cache(kmalloc_name[i], &kmalloc_cache[i], object_size)) {
            PR_ERROR("PANIC: Failed to initialize %s\n", kmalloc_name[i]);
            while (1) asm_hlt();
        }
        object_size <<= 1;
    }

    PR_OK("[SLUB] Ready. Buckets: %u (8B..2KB, order-0), Large (>2KB): direct NUMA Buddy.\n",
          KMALLOC_CACHE_SIZE);
}