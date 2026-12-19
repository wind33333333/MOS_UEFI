#include "../include/slub.h"
#include "percpu.h"
#include "../x64/cpu.h"
#include "../include/buddy.h"
#include "printk.h"

/* =========================================================================
 * 0. 内置 9 档通用 kmalloc 缓存池指针表（8 B ~ 2 KB，全系纯 order=0 单 4 KB 页）
 * ========================================================================= */

/** 静态指针数组：各控制块由 slub_init() 按实测 nr_possible_nodes 从 Buddy 连续切片构建 */
kmem_cache_t *kmalloc_cache[KMALLOC_CACHE_SIZE] = {0};

const char *kmalloc_name[KMALLOC_CACHE_SIZE] = {
    "kmalloc-8",  "kmalloc-16",  "kmalloc-32",  "kmalloc-64", "kmalloc-128",
    "kmalloc-256","kmalloc-512", "kmalloc-1k",  "kmalloc-2k"
};

/* =========================================================================
 * 1. 内部尺寸计算与内存辅助原语
 * ========================================================================= */

static inline void   *page_to_va(page_t *page) { return pa_to_va(page_to_pa(page)); }
static inline page_t *va_to_page(void *va)     { return pa_to_page(va_to_pa(va)); }

/**
 * @brief 获取当前系统应配置的动态 NUMA 节点槽位数（至少为 1）
 */
static inline uint32 slub_nr_nodes(void) {
    return (numa_info.nr_possible_nodes > 0U) ? numa_info.nr_possible_nodes : 1U;
}

/**
 * @brief 计算容纳 nr_nodes 个 64 B 对齐节点槽位的 kmem_cache_t 精确字节大小
 *
 * 供 slub_init.c 与 kmem_cache_create() 共同调用，确保内置池与动态池步长完全一致。
 *
 * @param nr_nodes 目标 NUMA 节点数量（>= 1）
 * @return uint64  64 字节对齐的完整结构体字节数
 */
uint64 slub_cache_struct_size(uint32 nr_nodes) {
    return (uint64)sizeof(kmem_cache_t) + (uint64)nr_nodes * (uint64)sizeof(kmem_cache_node_t);
}

/**
 * @brief 将请求对象大小向上取整至 >= 8 B 的最小 2 次幂
 *
 * 利用硬件 asm_lzcnt 单指令计算上取整 2 次幂，无分支循环开销。
 *
 * @param object_size 原始对象字节数（1 .. 2048）
 * @return uint32     对齐后的对象步长（8, 16, 32, ..., 2048）
 */
static inline uint32 object_size_align(uint32 object_size) {
    if (object_size <= 8U) return 8U;
    return 1U << (32U - (uint32)asm_lzcnt((uint64)(object_size - 1U) << 32));
}

/**
 * @brief 将 <= 2048 B 的请求尺寸 O(1) 映射至 kmalloc_cache[0..8] 档位下标
 *
 * 映射关系：8->0, 16->1, 32->2, 64->3, 128->4, 256->5, 512->6, 1024->7, 2048->8。
 *
 * @param size 请求字节数（1 .. 2048）
 * @return uint32 档位下标（0 .. 8）
 */
static inline uint32 kmalloc_index(uint64 size) {
    uint32 aligned = object_size_align((uint32)size);
    return (uint32)asm_tzcnt((uint64)aligned) - 3U;
}

/**
 * @brief 将 > 2048 B 的大块请求尺寸 O(1) 换算为 Buddy 分配阶数 order
 *
 * 映射关系：2049..4096 B -> order 0（命中 Buddy PCP）；4097..8192 B -> order 1；依此类推。
 *
 * @param size 请求字节数（2049 .. KMALLOC_MAX_SIZE）
 * @return uint32 Buddy 页块阶数 order
 */
static inline uint32 kmalloc_large_order(uint64 size) {
    uint64 pages = (size + PAGE_4K_SIZE - 1ULL) >> 12;
    return (pages <= 1ULL) ? 0U : (64U - (uint32)asm_lzcnt(pages - 1ULL));
}

/**
 * @brief 将一整张 4 KB 页按 obj_size 步长串联成嵌入式单向空闲链表
 *
 * 每个空闲对象的前 8 字节存放下一个空闲对象的线性地址，最后一个对象写 0 (NULL)。
 *
 * @param start_ptr 4 KB 页起始线性地址
 * @param obj_size  单个对象步长（>= 8 B）
 * @param obj_count 本页总对象数量（>= 2）
 */
static inline void free_list_init(void *start_ptr, uint32 obj_size, uint32 obj_count) {
    char *cur = (char *)start_ptr;
    for (uint32 i = 0U; i < obj_count - 1U; i++) {
        char *next_obj = cur + obj_size;
        *(uint64 *)cur = (uint64)next_obj;
        cur = next_obj;
    }
    *(uint64 *)cur = 0ULL;
}

/* =========================================================================
 * 2. 缓存池生命周期管理（格式化 / 动态创建 / 安全销毁）
 * ========================================================================= */

/**
 * @brief 格式化并初始化一个变长 kmem_cache_t 控制块（内置池与动态池完全统一）
 *
 * 依赖前置条件：percpu_static_init() 与 parse_numa_node() 已完成。
 *
 * @param cache_name  缓存池名称
 * @param cache       已按 slub_cache_struct_size(nr_nodes) 分配好的控制块指针
 * @param object_size 原始对象字节数（须在 1 .. 2048 B 之间）
 * @return boolean    初始化成功返回 TRUE，参数越界或 alloc_percpu OOM 返回 FALSE
 */
boolean kmem_cache_init(const char *cache_name, kmem_cache_t *cache, uint32 object_size) {
    if (cache == NULL || object_size == 0U || object_size > SLUB_MAX_OBJECT_SIZE) {
        return FALSE;
    }

    uint32 aligned_size = object_size_align(object_size);
    if (aligned_size > SLUB_MAX_OBJECT_SIZE) {
        return FALSE;
    }

    /* 1. 统一向动态 Per-CPU 分配器申请每核私有快路径槽位 */
    kmem_cache_cpu_t *cpu_slub = alloc_percpu(kmem_cache_cpu_t);
    if (cpu_slub == NULL) {
        PR_ERROR("slub: alloc_percpu failed for cache '%s'\n", cache_name ? cache_name : "?");
        return FALSE;
    }

    /* 2. 初始化核心几何参数与动态 NUMA 节点上限（恒为 order=0 单 4 KB 页） */
    uint32 nr_nodes        = slub_nr_nodes();
    cache->name            = cache_name;
    cache->object_size     = aligned_size;
    cache->object_per_slub = (uint32)(PAGE_4K_SIZE / aligned_size);
    cache->cpu_slub        = cpu_slub;
    cache->nr_nodes        = nr_nodes;

    /* 3. 初始化各动态 NUMA 节点的共享 partial 链表与独立自旋锁 */
    for (uint32 nid = 0U; nid < nr_nodes; nid++) {
        cache->node[nid].list_lock  = 0U;
        cache->node[nid].nr_partial = 0U;
        list_head_init(&cache->node[nid].partial_list);
    }

    /* 4. 显式清空所有逻辑 CPU 的私有快路径指针 */
    for (uint32 cpu = 0U; cpu < cpu_info.nr_possible_cpus; cpu++) {
        kmem_cache_cpu_t *c = per_cpu_ptr(cache->cpu_slub, cpu);
        c->freelist = NULL;
        c->page     = NULL;
    }

    return TRUE;
}

/**
 * @brief 动态创建自定义 SLUB 对象缓存池（最大支持 2048 B）
 *
 * 按当前实测 nr_possible_nodes 精确计算柔性数组控制块大小并一次 kmalloc 完成分配：
 *   - 1 节点：128 B（走 kmalloc-128，天然 128 B 对齐）；
 *   - 2 节点：192 B（走 kmalloc-256，天然 256 B 对齐）；
 *   - 4 节点：320 B（走 kmalloc-512，天然 512 B 对齐）；
 *   - 超大节点数（> 2 KB）：自动直通 Buddy，天然 4 KB 对齐。
 *
 * @param cache_name  缓存池名称
 * @param object_size 单个对象字节数（1 .. 2048 B）
 * @return kmem_cache_t* 成功返回控制块指针，参数非法或 OOM 返回 NULL
 */
kmem_cache_t *kmem_cache_create(const char *cache_name, uint32 object_size) {
    if (object_size == 0U || object_size > SLUB_MAX_OBJECT_SIZE) {
        PR_ERROR("slub: kmem_cache_create '%s' invalid size %u (max %u)\n",
                 cache_name ? cache_name : "?", object_size, SLUB_MAX_OBJECT_SIZE);
        return NULL;
    }

    uint64 alloc_size = slub_cache_struct_size(slub_nr_nodes());
    kmem_cache_t *cache = (kmem_cache_t *)kmalloc(alloc_size);
    if (cache == NULL) {
        return NULL;
    }

    if (!kmem_cache_init(cache_name, cache, object_size)) {
        kfree(cache);
        return NULL;
    }

    return cache;
}

/**
 * @brief 销毁由 kmem_cache_create 创建的动态缓存池并回收全部物理页与 Per-CPU 槽位
 *
 * 注意：调用方必须确保该缓存池所有已分配对象均已归还且无并发访问；
 *       禁止销毁内置的 kmalloc_cache[0..8] 通用缓存池。
 *
 * @param cache 待销毁的动态缓存池指针
 * @return int32 成功返回 0，非法或试图销毁内置池返回 -1
 */
int32 kmem_cache_destroy(kmem_cache_t *cache) {
    if (cache == NULL) return -1;

    /* 拦截销毁内置 9 档 kmalloc 通用池 */
    for (uint32 i = 0U; i < KMALLOC_CACHE_SIZE; i++) {
        if (cache == kmalloc_cache[i]) {
            return -1;
        }
    }

    /* 1. 回收各核当前冻结独占的活跃 Slab 页 */
    for (uint32 cpu = 0U; cpu < cpu_info.nr_possible_cpus; cpu++) {
        kmem_cache_cpu_t *c = per_cpu_ptr(cache->cpu_slub, cpu);
        if (c->page != NULL) {
            page_t *p = c->page;
            c->page     = NULL;
            c->freelist = NULL;
            p->flags      &= ~((1U << PG_SLUB) | (1U << PG_SLUB_FROZEN));
            p->slub_cache  = NULL;
            p->free_list   = NULL;
            buddy_free_pages(p);
        }
    }

    /* 2. 回收各动态 NUMA 节点 partial_list 中残留的所有 Slab 页 */
    for (uint32 nid = 0U; nid < cache->nr_nodes; nid++) {
        kmem_cache_node_t *n = &cache->node[nid];
        while (!list_empty(&n->partial_list)) {
            page_t *p = CONTAINER_OF(n->partial_list.next, page_t, list);
            list_del(&p->list);
            n->nr_partial--;
            p->flags      &= ~((1U << PG_SLUB) | (1U << PG_SLUB_FROZEN));
            p->slub_cache  = NULL;
            p->free_list   = NULL;
            buddy_free_pages(p);
        }
    }

    /* 3. 归还动态 Per-CPU 槽位与控制块自身（一次 kfree 释放柔性数组整体） */
    free_percpu(cache->cpu_slub);
    kfree(cache);
    return 0;
}

/* =========================================================================
 * 3. 核心分配与释放（本地纯热路径 + 独立跨节点路径 + PG_SLUB_FROZEN 状态机）
 * ========================================================================= */

/**
 * @brief 向指定 NUMA 节点 Buddy 申请一张全新 order=0 (4 KB) 页并切分为 SLUB 对象链
 *
 * 锁序约束：调用此函数时绝对不可持有任何 kmem_cache_node_t.list_lock，防止与 Buddy 死锁。
 * 注意：若目标节点 OOM，Buddy 可能经降级路由表返回其他节点的页，调用方应以 page_to_nid(slub)
 *       作为该页的真实归属节点。
 *
 * @param cache 目标缓存池
 * @param nid   目标逻辑 NUMA 节点 ID
 * @return page_t* 成功返回已格式化的 4 KB 页描述符，OOM 返回 NULL
 */
static page_t *new_slub(kmem_cache_t *cache, uint32 nid) {
    /* 纯 order=0 单页分配：本地节点时 100% 命中 Buddy percpu_pageset 无锁快路径 */
    page_t *slub = buddy_alloc_pages_node(0U, nid);
    if (slub == NULL) {
        return NULL;
    }

    void *va = page_to_va(slub);
    free_list_init(va, cache->object_size, cache->object_per_slub);

    slub->flags      |= (1U << PG_SLUB);
    slub->slub_cache  = cache;
    slub->free_list   = va;
    slub->using_count = 0U;
    slub->free_count  = cache->object_per_slub;
    list_head_init(&slub->list);

    return slub;
}

/**
 * @brief 从指定 SLUB 缓存池在本地 NUMA 节点分配一个对象（独立纯本地路径，零 nid 分支）
 *
 * 四级分配路径：
 *   1. L1 本核无锁快路径：关中断后直接弹出 c->freelist，零自旋锁、零跨核写；
 *   2. L1.5 回收远程归还对象：旧独占页 c->page 若已被他核释放了对象，直接就地复用；
 *   3. L2 节点 partial 池：持锁从本 NUMA 节点 partial_list 领用半满页并原子冻结；
 *   4. L3 Buddy 慢路径：解锁后向本地 NUMA Buddy 申请全新 order=0 页并冻结接管。
 *
 * @param cache 目标缓存池指针
 * @return void* 成功返回对象线性地址，OOM 返回 NULL
 */
void *kmem_cache_alloc(kmem_cache_t *cache) {
    if (cache == NULL) return NULL;

    uint64 irq_flags;
    local_irq_save(&irq_flags);

    kmem_cache_cpu_t *c = this_cpu_ptr(cache->cpu_slub);
    void *object = c->freelist;

    /* --- L1 本核无锁快路径：直接弹出空闲链表头，不碰任何共享字段与锁 --- */
    if (object != NULL) {
        c->freelist = (void *)(*(uint64 *)object);
        local_irq_restore(irq_flags);
        return object;
    }

    /* --- 慢路径 1：处理当前已耗尽的旧独占页 c->page --- */
    if (c->page != NULL) {
        page_t *old_page = c->page;
        uint32  old_nid  = page_to_nid(old_page);
        if (old_nid >= cache->nr_nodes) {
            old_nid = 0U;
        }
        kmem_cache_node_t *old_node = &cache->node[old_nid];

        spin_lock(&old_node->list_lock);
        if (old_page->free_list != NULL) {
            /* 远程核已向 old_page 归还对象：直接接管其 free_list 继续无锁分配 */
            c->freelist           = old_page->free_list;
            old_page->free_list   = NULL;
            old_page->using_count = cache->object_per_slub;
            spin_unlock(&old_node->list_lock);

            object      = c->freelist;
            c->freelist = (void *)(*(uint64 *)object);
            local_irq_restore(irq_flags);
            return object;
        }

        /* old_page 确实已 100% 满载：清除冻结标记并脱离本核，后续首次远程释放会自动挂回 partial */
        old_page->flags &= ~(1U << PG_SLUB_FROZEN);
        c->page = NULL;
        spin_unlock(&old_node->list_lock);
    }

    /* --- 慢路径 2：尝试从本地 NUMA 节点的 partial_list 领用一张半满页 --- */
    uint32 current_nid = this_cpu_read(&percpu_cpu_desc.nid);
    if (current_nid >= cache->nr_nodes) {
        current_nid = 0U;
    }
    kmem_cache_node_t *n = &cache->node[current_nid];
    page_t *new_page = NULL;

    spin_lock(&n->list_lock);
    if (!list_empty(&n->partial_list)) {
        new_page = CONTAINER_OF(n->partial_list.next, page_t, list);
        list_del(&new_page->list);
        n->nr_partial--;

        /* 在持锁状态下原子完成冻结与所有权接管，彻底杜绝跨核竞态 */
        new_page->flags      |= (1U << PG_SLUB_FROZEN);
        c->page               = new_page;
        c->freelist           = new_page->free_list;
        new_page->free_list   = NULL;
        new_page->using_count = cache->object_per_slub;
    }
    spin_unlock(&n->list_lock);

    /* --- 慢路径 3：节点 partial 池为空，解锁后向本地 NUMA Buddy 申请全新 4 KB 页 --- */
    if (new_page == NULL) {
        new_page = new_slub(cache, current_nid);
        if (new_page == NULL) {
            local_irq_restore(irq_flags);
            return NULL;
        }

        /* 新页尚未暴露给任何其他核，可直接冻结并接管 */
        new_page->flags      |= (1U << PG_SLUB_FROZEN);
        c->page               = new_page;
        c->freelist           = new_page->free_list;
        new_page->free_list   = NULL;
        new_page->using_count = cache->object_per_slub;
    }

    /* 从刚接管的新页弹出首个对象返回 */
    object      = c->freelist;
    c->freelist = (void *)(*(uint64 *)object);

    local_irq_restore(irq_flags);
    return object;
}

/**
 * @brief 从指定 SLUB 缓存池在目标 NUMA 节点 nid 上分配一个对象（支持跨节点代分配）
 *
 * 设计要点：
 *   1. 若 nid 为 NUMA_NO_NODE、越界或等于本核本地节点，直接转发至 kmem_cache_alloc() 走无锁快路径；
 *   2. 真正跨节点分配时绝不干扰本核独占页 c->page，也不给远端页打 PG_SLUB_FROZEN；
 *   3. 若目标节点 OOM 导致 Buddy 降级从其他节点借页，新页严格挂入其真实归属节点
 *      actual_nid = page_to_nid(new_page) 的 partial_list，保证与 kmem_cache_free() 锁归属 100% 一致。
 *
 * @param cache 目标缓存池指针
 * @param nid   目标逻辑 NUMA 节点 ID（传 NUMA_NO_NODE 或越界值时回退本地节点）
 * @return void* 成功返回目标节点上的对象线性地址，OOM 返回 NULL
 */
void *kmem_cache_alloc_node(kmem_cache_t *cache, uint32 nid) {
    if (cache == NULL) return NULL;

    /* 1. 未指定节点、越界或恰好命中本地节点：直接转发至纯本地无锁快路径 */
    if (nid == NUMA_NO_NODE || nid >= cache->nr_nodes ||
        nid == this_cpu_read(&percpu_cpu_desc.nid)) {
        return kmem_cache_alloc(cache);
    }

    /* 2. 跨节点零售路径：持目标节点锁从 partial_list 队头页弹出 1 个对象 */
    kmem_cache_node_t *n = &cache->node[nid];
    uint64 irq_flags;
    void  *object = NULL;

    spin_lock_irqsave(&n->list_lock, &irq_flags);
    if (!list_empty(&n->partial_list)) {
        page_t *page = CONTAINER_OF(n->partial_list.next, page_t, list);
        object          = page->free_list;
        page->free_list = (void *)(*(uint64 *)object);
        page->using_count++;

        /* 本页最后一个空闲对象被取走：状态跃迁 PARTIAL -> FULL，从 partial_list 摘除 */
        if (page->free_list == NULL) {
            list_del(&page->list);
            n->nr_partial--;
        }
        spin_unlock_irqrestore(&n->list_lock, irq_flags);
        return object;
    }
    spin_unlock_irqrestore(&n->list_lock, irq_flags);

    /* 3. 目标节点无可用半满页：解锁后向目标节点 Buddy 申请全新 order=0 页 */
    page_t *new_page = new_slub(cache, nid);
    if (new_page == NULL) {
        return NULL;
    }

    /*
     * 弹出第 1 个对象后，因 object_per_slub >= 2，new_page 必然至少剩余 1 个空闲对象；
     * 关键：按 page_to_nid(new_page) 确定真实归属节点（防止 Buddy OOM 降级借页后挂错节点链表）。
     */
    object                = new_page->free_list;
    new_page->free_list   = (void *)(*(uint64 *)object);
    new_page->using_count = 1U;

    uint32 actual_nid = page_to_nid(new_page);
    if (actual_nid >= cache->nr_nodes) {
        actual_nid = 0U;
    }
    kmem_cache_node_t *actual_node = &cache->node[actual_nid];

    spin_lock_irqsave(&actual_node->list_lock, &irq_flags);
    list_add(&new_page->list, &actual_node->partial_list);
    actual_node->nr_partial++;
    spin_unlock_irqrestore(&actual_node->list_lock, irq_flags);

    return object;
}

/**
 * @brief 将对象归还至指定 SLUB 缓存池
 *
 * 两级释放路径：
 *   1. L1 本核无锁快路径：对象属于本核当前独占页 c->page 时，直接头插回 c->freelist；
 *   2. L2 跨核/非独占页慢路径：在页所属 NUMA 节点锁保护下挂回 page->free_list 并递减 using_count；
 *      - 若页带有 PG_SLUB_FROZEN（正被他核独占），直接解锁返回，绝不触碰 partial_list 或 Buddy；
 *      - 若页从满载变为半满（using_count == object_per_slub - 1），挂入本节点 partial_list；
 *      - 若页彻底变空（using_count == 0）且节点滞回余量充足（nr_partial > SLUB_MIN_PARTIAL），
 *        从 partial_list 摘除后解锁归还 Buddy。
 *
 * @param cache  目标缓存池指针
 * @param object 待释放对象线性地址
 * @return int32 成功返回 0，非法指针或归属不匹配返回 -1
 */
int32 kmem_cache_free(kmem_cache_t *cache, void *object) {
    if (cache == NULL || object == NULL) return -1;

    /* 纯 order=0 单页引擎：va_to_page 直接定位主页，无需 compound_head */
    page_t *object_slub = va_to_page(object);
    if ((object_slub->flags & (1U << PG_SLUB)) == 0U || object_slub->slub_cache != cache) {
        return -1;
    }

    uint64 irq_flags;
    local_irq_save(&irq_flags);

    kmem_cache_cpu_t *c = this_cpu_ptr(cache->cpu_slub);

    /* --- L1 本核无锁快路径：直接归还到本核独占页的本地 freelist --- */
    if (c->page == object_slub) {
        *(uint64 *)object = (uint64)c->freelist;
        c->freelist       = object;
        local_irq_restore(irq_flags);
        return 0;
    }

    /* --- L2 慢路径：在页真实所属 NUMA 节点锁保护下归还对象并维护页状态机 --- */
    uint32 nid = page_to_nid(object_slub);
    if (nid >= cache->nr_nodes) {
        nid = 0U;
    }
    kmem_cache_node_t *n = &cache->node[nid];
    boolean free_to_buddy = FALSE;

    spin_lock(&n->list_lock);

    *(uint64 *)object      = (uint64)object_slub->free_list;
    object_slub->free_list = object;
    object_slub->using_count--;

    /* 仅当该页未被任何 CPU 冻结独占时，才允许更新 partial_list 或回收物理页 */
    if ((object_slub->flags & (1U << PG_SLUB_FROZEN)) == 0U) {
        if (object_slub->using_count == 0U) {
            /* 因 object_per_slub >= 2，using_count 从 1 降为 0 前该页必定已在 partial_list 上 */
            if (n->nr_partial > SLUB_MIN_PARTIAL) {
                list_del(&object_slub->list);
                n->nr_partial--;
                object_slub->flags      &= ~(1U << PG_SLUB);
                object_slub->slub_cache  = NULL;
                object_slub->free_list   = NULL;
                free_to_buddy            = TRUE;
            }
        } else if (object_slub->using_count == cache->object_per_slub - 1U) {
            /* 状态跃迁：FULL -> PARTIAL，挂入节点共享后备池供同节点各核领用 */
            list_add(&object_slub->list, &n->partial_list);
            n->nr_partial++;
        }
    }

    spin_unlock(&n->list_lock);
    local_irq_restore(irq_flags);

    /* 在完全解锁状态下归还 order=0 页给 Buddy（自动回流本核 PCP） */
    if (free_to_buddy) {
        buddy_free_pages(object_slub);
    }

    return 0;
}

/* =========================================================================
 * 4. 通用 kmalloc / kmalloc_node / kfree 接口
 * ========================================================================= */

/**
 * @brief 通用内核本地节点分配接口（直达 kmem_cache_alloc，零多余跳转与节点判断）
 *
 * 分流策略：
 *   - 1 .. 2048 B ：直达 kmem_cache_alloc(kmalloc_cache[idx])；
 *   - 2049 B .. 4 MB：直通本地 NUMA 节点 Buddy（2049..4096 B 命中 order=0 PCP 无锁缓存）。
 *
 * @param size 请求字节数
 * @return void* 成功返回内核线性地址，失败返回 NULL
 */
void *kmalloc(uint64 size) {
    if (size == 0ULL || size > KMALLOC_MAX_SIZE) {
        return NULL;
    }

    if (size <= SLUB_MAX_OBJECT_SIZE) {
        return kmem_cache_alloc(kmalloc_cache[kmalloc_index(size)]);
    }

    page_t *page = buddy_alloc_pages(kmalloc_large_order(size));
    return (page != NULL) ? page_to_va(page) : NULL;
}

/**
 * @brief 通用内核跨节点分配接口（在指定 NUMA 节点 nid 上分配）
 *
 * 分流策略：
 *   - 1 .. 2048 B ：交由 kmem_cache_alloc_node(kmalloc_cache[idx], nid)；
 *   - 2049 B .. 4 MB：直通目标 NUMA 节点 Buddy。
 *
 * @param size 请求字节数
 * @param nid  目标逻辑 NUMA 节点 ID（传 NUMA_NO_NODE 或越界值时回退本地节点）
 * @return void* 成功返回目标节点上的内核线性地址，失败返回 NULL
 */
void *kmalloc_node(uint64 size, uint32 nid) {
    if (size == 0ULL || size > KMALLOC_MAX_SIZE) {
        return NULL;
    }

    if (size <= SLUB_MAX_OBJECT_SIZE) {
        return kmem_cache_alloc_node(kmalloc_cache[kmalloc_index(size)], nid);
    }

    page_t *page = buddy_alloc_pages_node(kmalloc_large_order(size), nid);
    return (page != NULL) ? page_to_va(page) : NULL;
}

/**
 * @brief 通用内核内存释放接口（自动识别 SLUB 对象与 Buddy 直出页）
 *
 * @param va 由 kmalloc / kmalloc_node / kzalloc 返回的线性地址（允许传入 NULL）
 * @return int32 成功返回 0，非法地址返回 -1
 */
int32 kfree(void *va) {
    if (va == NULL) return 0;

    page_t *page = va_to_page(va);

    /* 分流 A：带有 PG_SLUB 标志 -> 交由对应 SLUB 缓存池释放 */
    if ((page->flags & (1U << PG_SLUB)) != 0U) {
        if (page->slub_cache == NULL) return -1;
        return kmem_cache_free(page->slub_cache, va);
    }

    /* 分流 B：Buddy 直出块 -> 必须按 4 KB 页首对齐，直接归还 Buddy */
    if (((uint64)va & (PAGE_4K_SIZE - 1ULL)) != 0ULL) {
        PR_ERROR("kfree: unaligned non-slub pointer %#lx\n", (uint64)va);
        return -1;
    }
    buddy_free_pages(page);
    return 0;
}