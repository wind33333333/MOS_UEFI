#include "../include/buddy.h"
#include "percpu.h"
#include "../x64/cpu.h"
#include "../include/printk.h"
#include "../init/memblock_init.h"
#include "../x64/numa_node.h"

buddy_system_t buddy_system = {0};

PERCPU pageset_t percpu_pageset = {0}; /* Buddy Per-CPU 单页本地缓存 */

/* =========================================================================
 * 1. 内部辅助：原子引用计数递减 & 本地节点 ID 安全读取
 * ========================================================================= */

/**
 * @brief 原子将 page->refcount 减 1 并返回递减后的值
 *
 * @param page 目标物理页描述符
 * @return int32 递减后的引用计数（>= 0），若原引用计数已为 0（Double-Free）返回 -1
 */
static inline int32 page_ref_dec_and_check(page_t *page) {
    uint32 ref = __atomic_load_n(&page->refcount, __ATOMIC_RELAXED);
    while (1) {
        if (ref == 0U) return -1;
        if (__atomic_compare_exchange_n(&page->refcount, &ref, ref - 1U,
                                        FALSE, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return (int32)(ref - 1U);
        }
    }
}

/**
 * @brief 读取当前 CPU 所属逻辑 NUMA 节点 ID 并钳位至合法 Zone 范围
 *
 * @return uint32 合法逻辑节点 ID（0 .. buddy_system.nr_nodes - 1）
 */
static inline uint32 buddy_local_nid(void) {
    uint32 nid = this_cpu_read(&percpu_cpu_desc.nid);
    if (nid >= buddy_system.nr_nodes) {
        nid = 0U;
    }
    return nid;
}

/* =========================================================================
 * 2. 底层持锁伙伴核心原语（摘块劈裂 & 伙伴融合）
 * ========================================================================= */

/**
 * @brief 从指定 NUMA Zone 摘除并向下劈裂出一个 2^order 物理页块
 *
 * 前置条件：调用者必须已经持有 zone->lock 且本地中断已关闭。
 *
 * @param zone      目标 NUMA Zone
 * @param order     请求阶数（0 .. MAX_ORDER）
 * @param alloc_nid 目标逻辑 NUMA 节点 ID
 * @return page_t*  成功返回首页描述符，本 Zone 无可用块返回 NULL
 */
static page_t *__buddy_alloc_locked(numa_zone_t *zone, uint32 order, uint32 alloc_nid) {
    page_t *page = NULL;
    uint32 current_order = order;

    /* 1. 从 order 阶向上搜寻第一个非空空闲链表 */
    while (current_order <= MAX_ORDER) {
        if (zone->free_area[current_order].count > 0U) {
            page = CONTAINER_OF(zone->free_area[current_order].list.next, page_t, list);
            list_del(&page->list);
            zone->free_area[current_order].count--;
            page->flags &= ~(1U << PG_BUDDY);
            break;
        }
        current_order++;
    }

    if (page == NULL) return NULL;

    /* 2. 逐阶向下劈裂，将右半伙伴块挂回对应阶数空闲链表 */
    while (current_order > order) {
        current_order--;

        page_t *buddy_half = page + (1ULL << current_order);
        page_reset_flags_keep_nid(buddy_half, alloc_nid);
        buddy_half->flags        |= (1U << PG_BUDDY);
        buddy_half->order         = current_order;
        buddy_half->refcount      = 0U;
        buddy_half->compound_head = 0ULL;

        list_add(&buddy_half->list, &zone->free_area[current_order].list);
        zone->free_area[current_order].count++;
    }

    zone->free_pages_count -= (1ULL << order);
    return page;
}

/**
 * @brief 将一个 2^order 物理页块向上融合并归还至指定 NUMA Zone
 *
 * 前置条件：调用者必须已经持有 zone->lock 且本地中断已关闭，且页面未带 PG_BUDDY/PG_PCP。
 *
 * @param zone  目标 NUMA Zone
 * @param page  待归还页块首页描述符
 * @param order 页块阶数（0 .. MAX_ORDER）
 * @param nid   页块所属逻辑 NUMA 节点 ID
 */
void __buddy_free_locked(numa_zone_t *zone, page_t *page, uint32 order, uint32 nid) {
    if ((page->flags & ((1U << PG_BUDDY) | (1U << PG_PCP))) != 0U) {
        PR_ERROR("PMM PANIC: Double free detected in buddy core! page=%p\n", page);
        return;
    }

    zone->free_pages_count += (1ULL << order);
    uint64 page_idx = (uint64)(page - buddy_system.vmemmap);

    /* 向上融合同阶、同 NUMA 节点、同处 PG_BUDDY 空闲态的伙伴块 */
    while (order < MAX_ORDER) {
        uint64  buddy_idx  = page_idx ^ (1ULL << order);
        page_t *buddy_page = buddy_system.vmemmap + buddy_idx;

        if ((buddy_page->flags & (1U << PG_BUDDY)) == 0U ||
            buddy_page->order != order ||
            page_to_nid(buddy_page) != nid) {
            break;
        }

        list_del(&buddy_page->list);
        zone->free_area[order].count--;
        buddy_page->flags &= ~(1U << PG_BUDDY);
        buddy_page->order  = 0U;

        if (buddy_idx < page_idx) {
            page     = buddy_page;
            page_idx = buddy_idx;
        }
        order++;
    }

    page_reset_flags_keep_nid(page, nid);
    page->order         = order;
    page->compound_head = 0ULL;
    page->flags        |= (1U << PG_BUDDY);
    list_add(&page->list, &zone->free_area[order].list);
    zone->free_area[order].count++;
}

/* =========================================================================
 * 3. Per-CPU 单页缓存（PCP）批量填充、批量回流与初始化接口
 * ========================================================================= */

/**
 * @brief PCP 低水位批量进货：持 1 次本地 Zone 锁批量提取最多 pcp->batch 张单页
 *
 * 前置条件：本地中断已关闭。
 *
 * @param pcp 当前核私有 pageset_t 指针
 * @return uint32 实际成功批发的单页数量
 */
static uint32 pcp_refill_batch(pageset_t *pcp) {
    uint32       nid       = buddy_local_nid();
    numa_zone_t *zone      = &buddy_system.zones[nid];
    uint32       target    = pcp->batch;
    uint32       harvested = 0U;

    spin_lock(&zone->lock);

    while (harvested < target) {
        page_t *page = __buddy_alloc_locked(zone, 0U, nid);
        if (page == NULL) {
            break; /* 本地节点已枯竭，有多少拿多少 */
        }

        /* 剥离 Buddy 身份，打上 PG_PCP 标志并尾插挂入本核链表（先清 compound_head 兼容 union） */
        page_reset_flags_keep_nid(page, nid);
        page->flags        |= (1U << PG_PCP);
        page->order         = 0U;
        page->refcount      = 0U;
        page->compound_head = 0ULL;

        list_add_tail(&page->list, &pcp->list);
        harvested++;
    }

    spin_unlock(&zone->lock);

    pcp->count += harvested;
    return harvested;
}

/**
 * @brief PCP 高水位批量回流：持 1 次本地 Zone 锁将链表尾部最冷的页批量退回 Buddy 融合
 *
 * 前置条件：本地中断已关闭。
 *
 * @param pcp            当前核私有 pageset_t 指针
 * @param count_to_drain 计划回流的页数
 */
static void pcp_drain_batch(pageset_t *pcp, uint32 count_to_drain) {
    if (count_to_drain == 0U || pcp->count == 0U) return;
    if (count_to_drain > pcp->count) {
        count_to_drain = pcp->count;
    }

    uint32       nid  = buddy_local_nid();
    numa_zone_t *zone = &buddy_system.zones[nid];

    spin_lock(&zone->lock);

    while (count_to_drain > 0U && pcp->count > 0U) {
        /* 冷尾淘汰策略：摘取链表尾部（list.prev）最久未用的冷页归还 Buddy，保留头部热页 */
        page_t *page = CONTAINER_OF(pcp->list.prev, page_t, list);
        list_del(&page->list);
        pcp->count--;
        count_to_drain--;

        page->flags &= ~(1U << PG_PCP);
        __buddy_free_locked(zone, page, 0U, nid);
    }

    spin_unlock(&zone->lock);
}

/**
 * @brief 按当前 CPU 所属 NUMA 节点内存规模自适应初始化本核 PCP 水位线
 *
 * 经验公式：每 128 MB 本地空闲内存分配 1 个 batch 额度，钳位在 [PCP_BATCH_MIN, PCP_BATCH_MAX]；
 * high = batch * PCP_HIGH_FACTOR，写入 high > 0 即标志着本核 PCP 正式激活上线。
 */
void buddy_pcp_init_cpu(void) {
    uint64 irq_flags;
    local_irq_save(&irq_flags);

    pageset_t *pcp = this_cpu_ptr(&percpu_pageset);
    list_head_init(&pcp->list);
    pcp->count      = 0U;
    pcp->alloc_hits = 0ULL;
    pcp->free_hits  = 0ULL;

    uint32 local_nid  = buddy_local_nid();
    uint64 node_pages = buddy_system.zones[local_nid].free_pages_count;
    uint32 batch      = (uint32)(node_pages >> 15); /* node_pages / 32768（每 128 MB 计 1） */
    if (batch < PCP_BATCH_MIN) batch = PCP_BATCH_MIN;
    if (batch > PCP_BATCH_MAX) batch = PCP_BATCH_MAX;

    pcp->batch = batch;
    pcp->high  = batch * PCP_HIGH_FACTOR;

    local_irq_restore(irq_flags);
}

/**
 * @brief 主动排空当前 CPU 本地 PCP 缓存（用于 CPU 下线、休眠或严重内存紧张）
 */
void pcp_drain_local(void) {
    uint64 irq_flags;
    local_irq_save(&irq_flags);

    pageset_t *pcp = this_cpu_ptr(&percpu_pageset);
    if (pcp->high > 0U && pcp->count > 0U) {
        pcp_drain_batch(pcp, pcp->count);
    }

    local_irq_restore(irq_flags);
}

/* =========================================================================
 * 4. 物理页分配与释放对外核心接口
 * ========================================================================= */

/**
 * @brief 在目标 NUMA 节点上分配 2^order 个连续 4 KB 物理页
 *
 * 两级路径：
 *   1. 快路径：order == 0 且目标为本核本地节点 -> 关中断直取本核 PCP（零自旋锁）；
 *   2. 慢路径：高阶块、显式跨节点或本地节点枯竭 -> 按预计算 SLIT 降级路由表逐节点加锁分配。
 *
 * @param order      分配阶数（0 .. MAX_ORDER）
 * @param target_nid 目标逻辑 NUMA 节点 ID（传 NUMA_NO_NODE 走本核本地节点）
 * @return page_t*   成功返回首页描述符（refcount 已原子置 1），OOM 返回 NULL
 */
page_t *buddy_alloc_pages_node(uint32 order, uint32 target_nid) {
    if (order > MAX_ORDER || buddy_system.zones == NULL) return NULL;

    /* 1. 归一化本地节点与目标节点 ID */
    uint32 local_nid = buddy_local_nid();
    if (target_nid == NUMA_NO_NODE) {
        target_nid = local_nid;
    } else if (target_nid >= buddy_system.nr_nodes) {
        target_nid = 0U;
    }

    /* --- 快路径：Order 0 且命中本核本地节点 -> 无锁直取 PCP --- */
    if (order == 0U && target_nid == local_nid) {
        uint64 irq_flags;
        local_irq_save(&irq_flags);

        pageset_t *pcp = this_cpu_ptr(&percpu_pageset);
        if (pcp->high > 0U) {
            if (pcp->count == 0U) {
                pcp_refill_batch(pcp);
            }

            if (pcp->count > 0U) {
                /* LIFO 热头弹出：复用刚刚释放、仍在 L1/L2 Cache 中的热页 */
                page_t *page = CONTAINER_OF(pcp->list.next, page_t, list);
                list_del(&page->list);
                pcp->count--;
                pcp->alloc_hits++;

                local_irq_restore(irq_flags);

                page_reset_flags_keep_nid(page, local_nid);
                page->order         = 0U;
                page->compound_head = 0ULL;
                __atomic_store_n(&page->refcount, 1U, __ATOMIC_RELEASE);
                return page;
            }
        }

        local_irq_restore(irq_flags);
    }

    /* --- 慢路径：按目标节点预计算的 SLIT 降级路由表逐级加锁分配 --- */
    numa_zone_t *target_zone = &buddy_system.zones[target_nid];
    page_t      *page        = NULL;
    uint32       alloc_nid   = target_nid;

    for (uint32 idx = 0U; idx < target_zone->fallback_count; idx++) {
        alloc_nid = target_zone->fallback_nids[idx];
        numa_zone_t *zone = &buddy_system.zones[alloc_nid];

        uint64 irq_flags;
        spin_lock_irqsave(&zone->lock, &irq_flags);
        page = __buddy_alloc_locked(zone, order, alloc_nid);
        spin_unlock_irqrestore(&zone->lock, irq_flags);

        if (page != NULL) break;
    }

    if (page == NULL) return NULL;

    /* 锁外初始化复合页首页与尾页元数据 */
    page_reset_flags_keep_nid(page, alloc_nid);
    page->order         = order;
    page->compound_head = 0ULL;

    if (order > 0U) {
        page->flags |= (1U << PG_HEAD);
        uint64 num_pages = 1ULL << order;
        for (uint64 i = 1ULL; i < num_pages; i++) {
            page_reset_flags_keep_nid(&page[i], alloc_nid);
            page[i].order         = 0U;
            page[i].refcount      = 0U;
            page[i].compound_head = ((uint64)page) | 1ULL;
        }
    }

    __atomic_store_n(&page->refcount, 1U, __ATOMIC_RELEASE);
    return page;
}

/**
 * @brief 释放物理页块（集成原子引用计数、PCP 无锁快路径与高水位批量回流）
 *
 * @param page 待释放页块首页描述符
 */
void buddy_free_pages(page_t *page) {
    if (page == NULL) return;

    /* 1. 拦截非法传入的复合页尾页 */
    if ((page->compound_head & 1ULL) != 0ULL) {
        PR_WARN("PMM WARN: Attempt to free a compound tail page %p, ignored.\n", page);
        return;
    }

    /* 2. 原子递减引用计数，统一捕获 Double-Free */
    int32 remain_ref = page_ref_dec_and_check(page);
    if (remain_ref < 0) {
        PR_ERROR("PMM ERROR: Double free (refcount == 0) on page %p!\n", page);
        return;
    }
    if (remain_ref > 0) {
        return;
    }

    uint32 order = page->order;
    if (order > MAX_ORDER) {
        PR_ERROR("PMM ERROR: Corrupted page order %u on page %p!\n", order, page);
        return;
    }

    uint32 nid = page_to_nid(page);
    if (nid >= buddy_system.nr_nodes) {
        PR_ERROR("PMM ERROR: Corrupted page nid %u on page %p!\n", nid, page);
        return;
    }

    /* --- 快路径：Order 0 且属于本核本地 NUMA 节点 -> 无锁头插压入 PCP --- */
    if (order == 0U) {
        uint64 irq_flags;
        local_irq_save(&irq_flags);

        pageset_t *pcp = this_cpu_ptr(&percpu_pageset);
        if (pcp->high > 0U && buddy_local_nid() == nid) {
            if ((page->flags & ((1U << PG_BUDDY) | (1U << PG_PCP))) != 0U) {
                local_irq_restore(irq_flags);
                PR_ERROR("PMM PANIC: Double free detected in PCP! page=%p\n", page);
                return;
            }

            page_reset_flags_keep_nid(page, nid);
            page->flags        |= (1U << PG_PCP);
            page->order         = 0U;
            page->compound_head = 0ULL;

            list_add(&page->list, &pcp->list);
            pcp->count++;
            pcp->free_hits++;

            /* 高水位触发：持锁 1 次将尾部最冷的 batch 个页批量退回 Buddy */
            if (pcp->count >= pcp->high) {
                pcp_drain_batch(pcp, pcp->batch);
            }

            local_irq_restore(irq_flags);
            return;
        }

        local_irq_restore(irq_flags);
    }

    /* --- 慢路径：高阶复合页、跨节点释放或本核 PCP 未激活 -> 直接归还目标 Zone --- */
    if (order > 0U) {
        uint64 num_pages = 1ULL << order;
        for (uint64 i = 1ULL; i < num_pages; i++) {
            page[i].compound_head = 0ULL;
            page[i].refcount      = 0U;
            page[i].order         = 0U;
            page_reset_flags_keep_nid(&page[i], nid);
        }
    }

    numa_zone_t *zone = &buddy_system.zones[nid];
    uint64 irq_flags;
    spin_lock_irqsave(&zone->lock, &irq_flags);
    __buddy_free_locked(zone, page, order, nid);
    spin_unlock_irqrestore(&zone->lock, irq_flags);
}

/**
 * @brief 启动期专用交接接口：清洗 2^order 块内全部页元数据后直接融合入库 Buddy
 *
 * @param page  页块首页描述符
 * @param order 页块阶数（0 .. MAX_ORDER）
 * @param nid   归属逻辑 NUMA 节点 ID
 */
void buddy_init_free_block(page_t *page, uint32 order, uint32 nid) {
    if (page == NULL || order > MAX_ORDER) return;
    if (nid >= buddy_system.nr_nodes) nid = 0U;

    uint64 num_pages = 1ULL << order;
    for (uint64 i = 0ULL; i < num_pages; i++) {
        page[i].refcount      = 0U;
        page[i].compound_head = 0ULL;
        page[i].order         = 0U;
        page_reset_flags_keep_nid(&page[i], nid);
    }

    numa_zone_t *zone = &buddy_system.zones[nid];
    uint64 irq_flags;
    spin_lock_irqsave(&zone->lock, &irq_flags);
    __buddy_free_locked(zone, page, order, nid);
    spin_unlock_irqrestore(&zone->lock, irq_flags);
}