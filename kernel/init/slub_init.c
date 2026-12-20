#include "memblock_init.h"
#include "slub.h"
#include "printk.h"

/* 内部初始化原语与内置 9 档 kmalloc 指针表声明（定义于 slub.c） */
extern uint64        slub_cache_struct_size(uint32 nr_nodes);
extern boolean       kmem_cache_init(const char *cache_name, kmem_cache_t *cache, uint16 object_size);
extern kmem_cache_t *kmalloc_cache[KMALLOC_CACHE_SIZE];
extern const char   *kmalloc_name[KMALLOC_CACHE_SIZE];

/* =========================================================================
 * SLUB 子系统引导初始化（按动态 NUMA 节点数从 Buddy 切片构建内置 9 档通用池）
 * ========================================================================= */

void slub_init(void) {
    PR_INFO("[SLUB] Bootstrapping dynamic-NUMA order-0 SLUB allocator (8B..2KB, >2KB via Buddy)...\n");

    uint32 nr_nodes     = (numa_info.nr_possible_nodes > 0U) ? numa_info.nr_possible_nodes : 1U;
    uint64 cache_stride = slub_cache_struct_size(nr_nodes);
    uint64 total_bytes  = (uint64)KMALLOC_CACHE_SIZE * cache_stride;

    /* 在 Buddy 接管前，通过 memblock 一次性按 64 B 对齐精确分配 9 个内置控制块并清零 */
    uint64 meta_pa = memblock_zalloc(total_bytes, 64ULL);
    if (meta_pa == 0ULL) {
        PR_ERROR("PANIC: [SLUB] memblock_zalloc failed for builtin kmalloc_cache (%lu bytes)\n",
                 total_bytes);
        while (1) asm_hlt();
    }

    uint8 *meta_base = (uint8 *)pa_to_va(meta_pa);

    /* 逐档切片并格式化 8, 16, 32, 64, 128, 256, 512, 1K, 2K 通用池 */
    uint16 object_size = 8U;
    for (uint16 i = 0U; i < KMALLOC_CACHE_SIZE; i++) {
        kmalloc_cache[i] = (kmem_cache_t *)(meta_base + (uint64)i * cache_stride);
        if (!kmem_cache_init(kmalloc_name[i], kmalloc_cache[i], object_size)) {
            PR_ERROR("PANIC: [SLUB] Failed to initialize %s\n", kmalloc_name[i]);
            while (1) asm_hlt();
        }
        object_size <<= 1;
    }

    PR_OK("[SLUB] Ready. Nodes: %u, CacheSize: %lu B, Buckets: %u (8B..2KB, order-0), Large (>2KB): Buddy.\n",
          nr_nodes, cache_stride, KMALLOC_CACHE_SIZE);
}