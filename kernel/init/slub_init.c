#include "slub.h"
#include "printk.h"

/* 内部初始化原语与内置 9 档 kmalloc 指针表声明（定义于 slub.c） */
extern uint64        slub_cache_struct_size(uint32 nr_nodes);
extern boolean       kmem_cache_init(const char *cache_name, kmem_cache_t *cache, uint32 object_size);
extern kmem_cache_t *kmalloc_cache[KMALLOC_CACHE_SIZE];
extern const char   *kmalloc_name[KMALLOC_CACHE_SIZE];

/* =========================================================================
 * SLUB 子系统引导初始化（按动态 NUMA 节点数从 Buddy 切片构建内置 9 档通用池）
 * ========================================================================= */

/**
 * @brief 初始化 SLUB 分配器：动态分配并格式化内置 9 档 kmalloc 通用池（8 B ~ 2 KB）
 *
 * 调用前置条件：
 *   - NUMA 拓扑解析已完成（parse_numa_node() 已确定 numa_info.nr_possible_nodes）；
 *   - Buddy 系统已就绪（pmm_mark_buddy_ready() 已执行）；
 *   - Per-CPU 子系统已完成静态区初始化（percpu_static_init() 已执行）。
 *
 * 自举设计（零复杂 bootstrap）：
 *   1. 按实测 nr_possible_nodes 计算单个变长 kmem_cache_t 的 64 B 对齐步长 cache_stride；
 *   2. 向已就绪的 Buddy 一次性申请足够容纳 9 个控制块的连续物理页（1~6 节点仅需 1 张 4 KB 页）；
 *   3. 原地切片填入 kmalloc_cache[0..8] 并完成格式化，之后 kmem_cache_create() 即可直接用 kmalloc。
 */
void slub_init(void) {
    PR_INFO("[SLUB] Bootstrapping dynamic-NUMA order-0 SLUB allocator (8B..2KB, >2KB via Buddy)...\n");

    uint32 nr_nodes     = (numa_info.nr_possible_nodes > 0U) ? numa_info.nr_possible_nodes : 1U;
    uint64 cache_stride = slub_cache_struct_size(nr_nodes);
    uint64 total_bytes  = (uint64)KMALLOC_CACHE_SIZE * cache_stride;

    /* 换算容纳 9 个内置控制块所需的最小 Buddy 阶数（常见 1~6 节点恒为 order = 0，仅 1 张 4 KB 页） */
    uint64 pages = (total_bytes + PAGE_4K_SIZE - 1ULL) >> 12;
    uint32 order = (pages <= 1ULL) ? 0U : (64U - (uint32)asm_lzcnt(pages - 1ULL));
    if (order > MAX_ORDER) {
        PR_ERROR("PANIC: [SLUB] Builtin cache metadata too large (%lu bytes, order=%d)\n",
                 total_bytes, order);
        while (1) asm_hlt();
    }

    page_t *meta_page = buddy_alloc_pages(order);
    if (meta_page == NULL) {
        PR_ERROR("PANIC: [SLUB] OOM allocating builtin kmalloc_cache metadata (order=%d)\n", order);
        while (1) asm_hlt();
    }

    uint8 *meta_base = (uint8 *)pa_to_va(page_to_pa(meta_page));
    asm_mem_set(meta_base, 0, (uint64)PAGE_4K_SIZE << order);

    /* 逐档切片并格式化 8, 16, 32, 64, 128, 256, 512, 1K, 2K 通用池 */
    uint32 object_size = 8U;
    for (uint32 i = 0U; i < KMALLOC_CACHE_SIZE; i++) {
        kmalloc_cache[i] = (kmem_cache_t *)(meta_base + (uint64)i * cache_stride);
        if (!kmem_cache_init(kmalloc_name[i], kmalloc_cache[i], object_size)) {
            PR_ERROR("PANIC: [SLUB] Failed to initialize %s\n", kmalloc_name[i]);
            while (1) asm_hlt();
        }
        object_size <<= 1;
    }

    PR_OK("[SLUB] Ready. Nodes: %d, CacheSize: %ld B, Buckets: %d (8B..2KB, order-0), Large (>2KB): Buddy.\n",
          nr_nodes, cache_stride, KMALLOC_CACHE_SIZE);
}