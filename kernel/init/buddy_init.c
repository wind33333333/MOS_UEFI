#include "buddy.h"
#include "../mm/percpu.h"
#include "memblock_init.h"
#include "../mm/pmm.h"
#include "slub.h"
#include "printk.h"

/* 伙伴系统最大阶对应的物理块字节大小（MAX_ORDER = 10 -> 4 MB） */
#define BUDDY_MAX_BLOCK_SIZE ((uint64)PAGE_4K_SIZE << MAX_ORDER)
#define BUDDY_ALIGN_DOWN(x)  ((x) & ~(BUDDY_MAX_BLOCK_SIZE - 1ULL))
#define BUDDY_ALIGN_UP(x)    (((x) + BUDDY_MAX_BLOCK_SIZE - 1ULL) & ~(BUDDY_MAX_BLOCK_SIZE - 1ULL))

typedef struct {
    uint64 va_start;
    uint64 va_end;
    uint32 nid;
} vmemmap_range_t;

/* 启动期 vmemmap 规划表（放在静态区避免占用内核栈） */
static vmemmap_range_t vmemmap_plan[MAX_MEMBLOCK_REGIONS];

/* =========================================================================
 * 1. vmemmap 规划与流式大页映射（先纯数学消毒，再一次性物理挂载）
 * ========================================================================= */

/**
 * @brief 阶段一：从 memblock.phys_map 投影并消毒 vmemmap 虚拟地址规划表
 *
 * 按 MAX_ORDER 块大小向外对齐，保证伙伴融合边界访问绝不越界缺页；
 * 排序后执行同节点合并与跨节点截断，最大化 1 GB / 2 MB 大页映射覆盖率。
 *
 * @return uint32 清洗后的有效 vmemmap 虚拟区间数
 */
static uint32 build_vmemmap_plan(void) {
    uint32 raw_count = 0U;

    for (uint32 i = 0U; i < memblock.phys_map.count; i++) {
        uint64 p_start = memblock.phys_map.region[i].base;
        uint64 p_size  = memblock.phys_map.region[i].size;
        if (p_size == 0ULL) continue;

        uint64 aligned_p_start = BUDDY_ALIGN_DOWN(p_start);
        uint64 aligned_p_end   = BUDDY_ALIGN_UP(p_start + p_size);

        uint64 va_start = PAGE_4K_ALIGN_DOWN((uint64)pa_to_page(aligned_p_start));
        uint64 va_end   = PAGE_4K_ALIGN((uint64)pa_to_page(aligned_p_end));

        vmemmap_plan[raw_count].va_start = va_start;
        vmemmap_plan[raw_count].va_end   = va_end;
        vmemmap_plan[raw_count].nid      = memblock.phys_map.region[i].nid;
        raw_count++;
    }

    if (raw_count == 0U) return 0U;

    /* 插入排序：严格按 va_start 升序排列 */
    for (uint32 i = 1U; i < raw_count; i++) {
        vmemmap_range_t key = vmemmap_plan[i];
        int32 j = (int32)i - 1;
        while (j >= 0 && vmemmap_plan[j].va_start > key.va_start) {
            vmemmap_plan[j + 1] = vmemmap_plan[j];
            j--;
        }
        vmemmap_plan[j + 1] = key;
    }

    /* 原地消毒：同 Node 重叠/接壤直接融合，跨 Node 重叠向右截断 */
    uint32 clean_count = 1U;
    for (uint32 i = 1U; i < raw_count; i++) {
        vmemmap_range_t *prev = &vmemmap_plan[clean_count - 1U];
        vmemmap_range_t  curr = vmemmap_plan[i];

        if (curr.nid == prev->nid && curr.va_start <= prev->va_end) {
            if (curr.va_end > prev->va_end) {
                prev->va_end = curr.va_end;
            }
        } else {
            if (curr.va_start < prev->va_end) {
                curr.va_start = prev->va_end;
            }
            if (curr.va_start >= curr.va_end) {
                continue;
            }
            vmemmap_plan[clean_count++] = curr;
        }
    }

    return clean_count;
}

/**
 * @brief 阶段二：按 1 GB -> 2 MB -> 4 KB 贪心策略向目标节点申请物理页并映射 vmemmap
 */
static void mount_vmemmap_clean(uint64 va_start, uint64 va_end, uint32 nid) {
    uint64 va_curr = va_start;

    while (va_curr < va_end) {
        uint64 remaining  = va_end - va_curr;
        uint64 step_size  = PAGE_4K_SIZE;
        uint64 map_flags  = PAGE_KERNEL_DATA_RW;
        uint64 vmemmap_pa = 0ULL;

        /* 1 档：1 GB 巨页 */
        if ((va_curr & PAGE_1G_OFFSET_MASK) == 0ULL && remaining >= PAGE_1G_SIZE) {
            vmemmap_pa = memblock_alloc_node(PAGE_1G_SIZE, PAGE_1G_SIZE, nid);
            if (vmemmap_pa != 0ULL) {
                step_size  = PAGE_1G_SIZE;
                map_flags |= SW_FLAG_MAX_1G;
                goto do_map;
            }
        }

        /* 2 档：2 MB 大页 */
        if ((va_curr & PAGE_2M_OFFSET_MASK) == 0ULL && remaining >= PAGE_2M_SIZE) {
            vmemmap_pa = memblock_alloc_node(PAGE_2M_SIZE, PAGE_2M_SIZE, nid);
            if (vmemmap_pa != 0ULL) {
                step_size  = PAGE_2M_SIZE;
                map_flags |= SW_FLAG_MAX_2M;
                goto do_map;
            }
        }

        /* 3 档：4 KB 兜底 */
        step_size  = PAGE_4K_SIZE;
        vmemmap_pa = memblock_alloc_node(PAGE_4K_SIZE, PAGE_4K_SIZE, nid);
        if (vmemmap_pa == 0ULL) {
            PR_ERROR("[BUDDY] OOM allocating vmemmap (4KB) for Node %u!\n", nid);
            while (1) asm_hlt();
        }

    do_map:
        asm_mem_set(pa_to_va(vmemmap_pa), 0, step_size);
        vm_map_range(&kernel_space, va_curr, vmemmap_pa, step_size, map_flags);
        va_curr += step_size;
    }
}

static void vmemmap_init(void) {
    uint32 plan_count = build_vmemmap_plan();
    for (uint32 i = 0U; i < plan_count; i++) {
        mount_vmemmap_clean(vmemmap_plan[i].va_start,
                            vmemmap_plan[i].va_end,
                            vmemmap_plan[i].nid);
    }
}

/* =========================================================================
 * 2. 动态 NUMA Zone 元数据分配与 SLIT 降级路由表预计算
 * ========================================================================= */

/**
 * @brief 按 numa_info.nr_possible_nodes 通过 memblock 按需动态分配 zones 数组与各节点降级路由表
 *
 * 必须在 memblock.memory 移交伙伴系统之前调用（此时 memblock 仍可分配启动元数据）。
 */
static void buddy_alloc_zones(void) {
    uint32 nr_nodes = (numa_info.nr_possible_nodes > 0U) ? numa_info.nr_possible_nodes : 1U;
    buddy_system.nr_nodes = nr_nodes;

    /* 1. 分配 64 B 对齐的动态 Zone 数组，杜绝跨节点 lock 伪共享 */
    uint64 zones_bytes = (uint64)nr_nodes * sizeof(numa_zone_t);
    uint64 zones_pa    = memblock_zalloc(zones_bytes, 8);
    if (zones_pa == 0ULL) {
        PR_ERROR("PANIC: [BUDDY] memblock_zalloc failed for zones (nodes=%u, bytes=%lu)\n",
                 nr_nodes, zones_bytes);
        while (1) asm_hlt();
    }
    buddy_system.zones = (numa_zone_t *)pa_to_va(zones_pa);

    /* 2. 为每个 NUMA Zone 按需分配独立的降级路由表并初始化空闲链表 */
    uint64 row_bytes = (uint64)nr_nodes * sizeof(uint32);
    for (uint32 n = 0U; n < nr_nodes; n++) {
        numa_zone_t *zone = &buddy_system.zones[n];

        uint64 fallback_pa = memblock_zalloc(row_bytes, 8ULL);
        if (fallback_pa == 0ULL) {
            PR_ERROR("PANIC: [BUDDY] memblock_zalloc failed for zone[%u].fallback_nids (%lu bytes)\n",
                     n, row_bytes);
            while (1) asm_hlt();
        }
        zone->fallback_nids = (uint32 *)pa_to_va(fallback_pa);

        for (uint8 order = 0U; order <= MAX_ORDER; order++) {
            list_head_init(&zone->free_area[order].list);
        }
    }
}
/**
 * @brief 为每个 NUMA Zone 预计算按 SLIT 物理距离升序排列的降级路由表
 *
 * 策略：
 *   - fallback_nids[0] 恒为 target_nid 本身（最高优先级）；
 *   - 其余备选节点仅纳入当前在线节点（numa_node_online(i)），跳过热插拔离线空槽，
 *     避免 OOM 回退路径白白争抢空 Zone 的自旋锁；
 *   - 未来热插拔节点上线后，只需重新调用本函数即可刷新全系统路由表。
 */
void buddy_build_zonelists(void) {
    uint32 nr_nodes = buddy_system.nr_nodes;

    PR_INFO("[BUDDY] Building NUMA fallback zonelists (possible=%d, online=%d):\n",
            nr_nodes, numa_info.nr_online_nodes);

    for (uint32 target_nid = 0U; target_nid < nr_nodes; target_nid++) {
        numa_zone_t *zone  = &buddy_system.zones[target_nid];
        uint32       count = 0U;

        /* 第 0 位恒为目标本节点 */
        zone->fallback_nids[count++] = target_nid;

        /* 收集所有其他在线节点作为远端降级候选 */
        uint32 sort_start = count;
        for (uint32 i = 0U; i < nr_nodes; i++) {
            if (i != target_nid && numa_node_online(i)) {
                zone->fallback_nids[count++] = i;
            }
        }

        /* 按 SLIT 物理距离升序排序（同距离按较小节点 ID 确定性打破平局） */
        for (uint32 i = sort_start; i < count; i++) {
            for (uint32 j = i + 1U; j < count; j++) {
                uint32 node_a = zone->fallback_nids[i];
                uint32 node_b = zone->fallback_nids[j];

                uint8 dist_a = numa_node_distance(target_nid, node_a);
                uint8 dist_b = numa_node_distance(target_nid, node_b);

                if (dist_b < dist_a || (dist_b == dist_a && node_b < node_a)) {
                    zone->fallback_nids[i] = node_b;
                    zone->fallback_nids[j] = node_a;
                }
            }
        }

        zone->fallback_count = count;

        /* 打印本节点最终降级路由链及对应 SLIT 距离 */
        PR_INFO("  Node %d [%s] (count=%d): ",
                target_nid,
                numa_node_online(target_nid) ? "ONLINE " : "OFFLINE",
                count);
        for (uint32 i = 0U; i < count; i++) {
            uint32 nid  = zone->fallback_nids[i];
            uint8  dist = numa_node_distance(target_nid, nid);
            if (i > 0U) {
                color_printk(CYAN,BLACK," -> ");
            }
            color_printk(CYAN,BLACK,"%d(d=%d)", nid, (uint32)dist);
        }
        color_printk(CYAN,BLACK,"\n");
    }
}

/* =========================================================================
 * 3. 伙伴系统 NUMA 感知初始化总入口
 * ========================================================================= */

void buddy_system_init(void) {
    /* 1. 映射全局 struct page 数组（区间消毒 + NUMA 本地大页流式挂载） */
    vmemmap_init();
    buddy_system.vmemmap = (page_t *)vm_layout.vmemmap_start;

    /* 2. 按实测 nr_possible_nodes 动态分配并初始化所有 NUMA Zone 与路由缓冲池 */
    buddy_alloc_zones();

    /* 3. 基于在线位图与 SLIT 距离预计算各 Zone 降级路由表 */
    buddy_build_zonelists();

    /* 4. 将 memblock.memory 中的全部空闲物理页按最大对齐阶数移交伙伴系统 */
    uint32 memory_count = memblock.memory.count;
    for (uint32 i = 0U; i < memory_count; i++) {
        memblock_region_t *region = &memblock.memory.region[i];
        uint64 start_pa = region->base;
        uint64 count    = region->size >> 12;
        if (count == 0ULL) continue;

        uint32 region_nid = region->nid;
        if (region_nid == NUMA_NO_NODE || region_nid >= buddy_system.nr_nodes) {
            region_nid = 0U;
        }

        uint64 start_idx = (uint64)(pa_to_page(start_pa) - buddy_system.vmemmap);
        uint64 end_idx   = start_idx + count;

        while (start_idx < end_idx) {
            uint8 order = MAX_ORDER;
            while (order > 0U) {
                if ((start_idx & ((1ULL << order) - 1ULL)) == 0ULL &&
                    (start_idx + (1ULL << order) <= end_idx)) {
                    break;
                }
                order--;
            }

            page_t *p = buddy_system.vmemmap + start_idx;
            buddy_init_free_block(p, order, region_nid);
            start_idx += (1ULL << order);
        }

        /* 本区间全部入库完毕后再清零记录（避免在内层 while 重复递减导致 count 下溢） */
        region->base = 0ULL;
        region->size = 0ULL;
        region->nid  = NUMA_NO_NODE;
        region->type = EFI_RESERVED_MEMORY_TYPE;
    }
    memblock.memory.count = 0U;

    /* 5. 标记 memblock.reserved 页状态：固件/低 1 MB 打 PG_RESERVED，早期 RAM 设 refcount=1 以便回收 */
    for (uint32 i = 0U; i < memblock.reserved.count; i++) {
        memblock_region_t *r = &memblock.reserved.region[i];
        uint64 start_pa = PAGE_4K_ALIGN_DOWN(r->base);
        uint64 end_pa   = PAGE_4K_ALIGN(r->base + r->size);
        uint32 nid      = (r->nid == NUMA_NO_NODE || r->nid >= buddy_system.nr_nodes) ? 0U : r->nid;
        boolean reclaimable = (r->type == EFI_CONVENTIONAL_MEMORY && start_pa >= 0x100000ULL);

        for (uint64 pa = start_pa; pa < end_pa; pa += PAGE_4K_SIZE) {
            page_t *p = pa_to_page(pa);
            page_reset_flags_keep_nid(p, nid);
            p->order = 0U;
            if (reclaimable) {
                p->refcount = 1U; /* 兼容后续 buddy_free_pages() 的引用计数递减校验 */
            } else {
                p->flags |= (1U << PG_RESERVED);
            }
        }
    }

    /* 6. 按各逻辑 CPU 所属 NUMA 节点内存规模统一自适应初始化全核 PCP 水位 */
    for (uint32 cpu = 0U; cpu < cpu_info.nr_possible_cpus; cpu++) {
        pageset_t *pageset = per_cpu_ptr(&percpu_pageset, cpu);
        list_head_init(&pageset->list);
        pageset->count      = 0U;
        pageset->alloc_hits = 0ULL;
        pageset->free_hits  = 0ULL;

        uint32 cpu_nid = cpu_lid_to_numa_lid(cpu);
        if (cpu_nid >= buddy_system.nr_nodes) {
            cpu_nid = 0U;
        }
        uint64 node_pages = buddy_system.zones[cpu_nid].free_pages_count;
        uint32 batch      = (uint32)(node_pages >> 15);
        if (batch < PCP_BATCH_MIN) batch = PCP_BATCH_MIN;
        if (batch > PCP_BATCH_MAX) batch = PCP_BATCH_MAX;

        pageset->batch = batch;
        pageset->high  = batch * PCP_HIGH_FACTOR;
    }

    /* 7. 切换 PMM 门面至 Buddy 就绪态（VMM 与 Per-CPU 自动切走 Buddy 分配路径） */
    pmm_mark_buddy_ready();

    /* 8. 打印各 NUMA 节点空闲内存接管统计 */
    uint64 total_free_pages = 0ULL;
    for (uint32 n = 0U; n < buddy_system.nr_nodes; n++) {
        uint64 node_pages = buddy_system.zones[n].free_pages_count;
        total_free_pages += node_pages;
        PR_INFO("  -> NUMA Node %u Free Memory: %lu MB (%lu pages, online=%u)\n",
                n, (node_pages << 12) / 1024ULL / 1024ULL, node_pages,
                numa_node_online(n));
    }

    PR_OK("NUMA-Aware Buddy System init success. Possible Nodes: %u, Online Nodes: %u, Total Free: %lu MB\n",
          buddy_system.nr_nodes, numa_info.nr_online_nodes,
          (total_free_pages << 12) / 1024ULL / 1024ULL);
}