#include "../x64/numa_node.h"
#include "../x64/acpi.h"
#include "../x64/cpu.h"
#include "memblock_init.h"
#include "printk.h"

/* =========================================================================
 * 0. 物理/逻辑节点映射、动态表分配与 SRAT 条目解析公共辅助原语
 * ========================================================================= */

/**
 * @brief 将稀疏 32 位物理 Proximity Domain 映射为紧凑连续的逻辑 Node ID（0 .. nr_possible_nodes - 1）
 *
 * 前置不变量：
 *   - numa_alloc_tables() 已将 pnid_table 全部初始化为空槽哨兵 NUMA_NO_NODE (0xFFFFFFFFU)；
 *   - srat_extract_entry() 已拦截 pnid == NUMA_NO_NODE，确保不会与空槽哨兵冲突。
 *
 * @param pnid   32 位物理 Proximity Domain ID
 * @return uint32 对应的逻辑 NUMA 节点 ID
 */
static uint32 pnid_to_lnid(uint32 pnid) {
    uint32  max_nodes = numa_info.nr_possible_nodes;
    uint32 *table     = numa_info.pnid_table;

    for (uint32 i = 0U; i < max_nodes; i++) {
        if (table[i] == pnid) {
            return i;        /* 已注册，直接返回逻辑节点 ID */
        }
        if (table[i] == NUMA_NO_NODE) {
            table[i] = pnid; /* 命中首个空槽，原地注册并返回 */
            return i;
        }
    }

    PR_ERROR("[NUMA] Logical node overflow (possible=%d)\n", max_nodes);
    while (1) asm_hlt();
}

/**
 * @brief 将逻辑 Node ID 反查回物理 Proximity Domain（供 SLIT 矩阵压缩查表使用）
 *
 * @param lnid   逻辑 NUMA 节点 ID
 * @return uint32 对应的 32 位物理 Proximity Domain，越界返回 NUMA_NO_NODE
 */
static uint32 lnid_to_pnid(uint32 lnid) {
    if (lnid >= numa_info.nr_possible_nodes || numa_info.pnid_table == NULL) {
        return NUMA_NO_NODE;
    }
    return numa_info.pnid_table[lnid];
}

/**
 * @brief 按精确拓扑尺寸通过 memblock 逐表动态分配 NUMA 元数据并填充安全初值
 *
 * 对齐与初值策略：
 *   - online_bitmap 按 64 B 缓存行对齐（与 cpu_init.c 保持一致，避免伪共享）；
 *   - cpuid_to_lnid_table 与 pnid_table 全部预填 NUMA_NO_NODE (0xFFFFFFFFU)；
 *   - numa_distance 默认初始化为扁平拓扑（对角线 10，跨节点 20），无 SLIT 表亦立即可用。
 *
 * @param nr_nodes 系统可能存在的逻辑 NUMA 节点总数（>= 1 且 < NUMA_NO_NODE）
 * @param mem_cap  待分配的 numa_mem_region 数组容量（为 0 时不分配，指针置 NULL）
 */
static void numa_alloc_tables(uint32 nr_nodes, uint32 mem_cap) {
    uint32 nr_cpus      = (cpu_info.nr_possible_cpus > 0U) ? cpu_info.nr_possible_cpus : 1U;
    uint32 bitmap_words = (uint32)(((uint64)nr_nodes + 63ULL) >> 6);

    numa_info.nr_possible_nodes = nr_nodes;
    numa_info.nr_online_nodes   = 0U;
    numa_info.numa_mem_count    = 0U;

    /* 1. 按需逐表向 memblock 申请清零物理内存 */
    uint64 pa_bitmap  = memblock_zalloc((uint64)bitmap_words * sizeof(uint64), 64ULL);
    uint64 pa_cpu_map = memblock_zalloc((uint64)nr_cpus * sizeof(uint32), 8ULL);
    uint64 pa_domain  = memblock_zalloc((uint64)nr_nodes * sizeof(uint32), 8ULL);
    uint64 pa_dist    = memblock_zalloc((uint64)nr_nodes * (uint64)nr_nodes * sizeof(uint8), 8ULL);
    uint64 pa_mem_reg = (mem_cap > 0U)
                            ? memblock_zalloc((uint64)mem_cap * sizeof(numa_mem_region_t), 8ULL)
                            : 0ULL;

    if (pa_bitmap == 0ULL || pa_cpu_map == 0ULL || pa_domain == 0ULL ||
        pa_dist == 0ULL || (mem_cap > 0U && pa_mem_reg == 0ULL)) {
        PR_ERROR("PANIC: [NUMA] memblock_zalloc failed for metadata tables (nodes=%d, mem_cap=%d)\n",
                 nr_nodes, mem_cap);
        while (1) asm_hlt();
    }

    /* 2. 挂载高半区虚拟地址指针（online_bitmap 与 numa_mem_region 已由 memblock_zalloc 清零） */
    numa_info.online_bitmap       = (uint64 *)pa_to_va(pa_bitmap);
    numa_info.cpuid_to_lnid_table = (uint32 *)pa_to_va(pa_cpu_map);
    numa_info.pnid_table          = (uint32 *)pa_to_va(pa_domain);
    numa_info.numa_distance       = (uint8  *)pa_to_va(pa_dist);
    numa_info.numa_mem_region     = (mem_cap > 0U) ? (numa_mem_region_t *)pa_to_va(pa_mem_reg) : NULL;

    /* 3. 填充非零安全初值 */
    for (uint32 i = 0U; i < nr_cpus; i++) {
        numa_info.cpuid_to_lnid_table[i] = NUMA_NO_NODE;
    }

    for (uint32 i = 0U; i < nr_nodes; i++) {
        numa_info.pnid_table[i] = NUMA_NO_NODE;
    }

    for (uint32 i = 0U; i < nr_nodes; i++) {
        for (uint32 j = 0U; j < nr_nodes; j++) {
            numa_info.numa_distance[(uint64)i * (uint64)nr_nodes + (uint64)j] =
                (i == j) ? NUMA_LOCAL_DISTANCE : NUMA_REMOTE_DISTANCE;
        }
    }
}

/**
 * @brief 无 SRAT 或 SRAT 无有效节点时的单节点 UMA 兜底初始化
 *
 * 保证下游 Buddy / SLUB / 调度器始终面对 nr_possible_nodes >= 1 且
 * cpuid_to_lnid_table / numa_distance 全部合法非空的统一不变量。
 */
static void numa_init_uma_fallback(void) {
    PR_INFO("[ACPI] No valid SRAT topology found. Falling back to single-node UMA (Node 0).\n");

    numa_alloc_tables(1U, 0U);
    numa_info.pnid_table[0] = 0U;
    numa_set_node_online(0U);

    uint32 nr_cpus = (cpu_info.nr_possible_cpus > 0U) ? cpu_info.nr_possible_cpus : 1U;
    for (uint32 i = 0U; i < nr_cpus; i++) {
        numa_info.cpuid_to_lnid_table[i] = 0U;
    }
}

/**
 * @brief 统一解析单条 SRAT 子表记录，提取物理 Proximity Domain 与条目属性
 *
 * Pass 1（统计扫描）与 Pass 2（正式填充）共用本解析函数，确保两遍语义严格一致：
 *   - SRAT_TYPE_LAPIC  (0)：仅处理 Enabled (Bit 0)，对应节点视为 online；
 *   - SRAT_TYPE_MEMORY (1)：处理 Enabled (Bit 0) 或 HotPluggable (Bit 1)，仅 Enabled 置位 online；
 *   - SRAT_TYPE_X2APIC (2)：仅处理 Enabled (Bit 0)，对应节点视为 online；
 *   - 显式拦截 domain == NUMA_NO_NODE (0xFFFFFFFFU)，避免与 pnid_table 空槽哨兵碰撞。
 *
 * @param entry         当前 SRAT 子表只读头指针
 * @param out_domain    输出：32 位物理 Proximity Domain ID
 * @param out_is_mem    输出：是否为 Type 1 内存区域条目
 * @param out_is_online 输出：该条目是否表明所属节点当前在线（Enabled）
 * @return boolean      条目有效返回 TRUE，忽略、截断或非法返回 FALSE
 */
static boolean srat_extract_entry(const srat_entry_header_t *entry,
                                  uint32  *out_domain,
                                  boolean *out_is_mem,
                                  boolean *out_is_online) {
    uint32  domain    = NUMA_NO_NODE;
    boolean is_mem    = FALSE;
    boolean is_online = FALSE;

    if (entry->type == SRAT_TYPE_LAPIC) {
        if (entry->length < sizeof(srat_apic_t)) {
            return FALSE;
        }
        const srat_apic_t *apic = (const srat_apic_t *)entry;
        if ((apic->flags & 0x01U) == 0U) {
            return FALSE;
        }

        /* 拼装 ACPI 规范中拆分存放的 32 位物理 Proximity Domain（低 8 位 + 高 24 位） */
        domain    = (uint32)apic->proximity_domain_lo |
                    ((uint32)apic->proximity_domain_hi[0] << 8) |
                    ((uint32)apic->proximity_domain_hi[1] << 16) |
                    ((uint32)apic->proximity_domain_hi[2] << 24);
        is_mem    = FALSE;
        is_online = TRUE;
    } else if (entry->type == SRAT_TYPE_MEMORY) {
        if (entry->length < sizeof(srat_memory_t)) {
            return FALSE;
        }
        const srat_memory_t *mem = (const srat_memory_t *)entry;
        if ((mem->flags & 0x03U) == 0U) {
            return FALSE;
        }

        domain    = mem->proximity_domain;
        is_mem    = TRUE;
        is_online = ((mem->flags & 0x01U) != 0U) ? TRUE : FALSE;
    } else if (entry->type == SRAT_TYPE_X2APIC) {
        if (entry->length < sizeof(srat_x2apic_t)) {
            return FALSE;
        }
        const srat_x2apic_t *x2apic = (const srat_x2apic_t *)entry;
        if ((x2apic->flags & 0x01U) == 0U) {
            return FALSE;
        }

        domain    = x2apic->proximity_domain;
        is_mem    = FALSE;
        is_online = TRUE;
    } else {
        return FALSE;
    }

    /* 拦截与内部空槽哨兵值 NUMA_NO_NODE (0xFFFFFFFFU) 冲突的异常物理域号 */
    if (domain == NUMA_NO_NODE) {
        PR_WARN("[NUMA] Ignoring SRAT entry with reserved domain 0xFFFFFFFF.\n");
        return FALSE;
    }

    *out_domain    = domain;
    *out_is_mem    = is_mem;
    *out_is_online = is_online;
    return TRUE;
}

/* =========================================================================
 * 1. 两遍扫描解析 SRAT（System Resource Affinity Table）
 * ========================================================================= */

/**
 * @brief SRAT Pass 1：基于通用子表游标只读预扫描，零临时数组统计精确节点数与内存区间数
 *
 * @param out_node_count 输出：唯一物理 Proximity Domain 总数（即 nr_possible_nodes）
 * @param out_mem_count  输出：有效 Type 1 内存区域条目总数
 */
static void srat_pass1_count(uint32 *out_node_count, uint32 *out_mem_count) {
    uint32 unique_nodes = 0U;
    uint32 mem_regions  = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_SRAT, ACPI_SUBTABLE_TYPE_ANY, srat_entry_header_t, entry) {
        uint32  domain    = 0U;
        boolean is_mem    = FALSE;
        boolean is_online = FALSE;

        if (!srat_extract_entry(entry, &domain, &is_mem, &is_online)) {
            continue;
        }

        if (is_mem) {
            mem_regions++;
        }

        /* 向前扫描至当前条目之前，检查该物理域号是否已计过数 */
        boolean seen = FALSE;
        ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_SRAT, ACPI_SUBTABLE_TYPE_ANY, srat_entry_header_t, prev) {
            if (prev == entry) {
                break;
            }
            uint32  prev_domain = 0U;
            boolean prev_mem    = FALSE;
            boolean prev_online = FALSE;
            if (srat_extract_entry(prev, &prev_domain, &prev_mem, &prev_online) &&
                prev_domain == domain) {
                seen = TRUE;
                break;
            }
        }

        if (!seen) {
            unique_nodes++;
        }
    }

    *out_node_count = unique_nodes;
    *out_mem_count  = mem_regions;
}

/**
 * @brief 解析 ACPI SRAT，完成动态表分配、CPU/内存亲和性绑定与在线位图置位
 *
 * @return boolean 成功解析有效 SRAT 返回 TRUE；触发单节点 UMA 兜底返回 FALSE
 */
static boolean acpi_parse_srat(void) {
    const srat_t *srat_ptr = (const srat_t *)acpi_get_table(ACPI_SIG_SRAT, 0U);
    if (srat_ptr == NULL || srat_ptr->header.length <= sizeof(srat_t)) {
        numa_init_uma_fallback();
        return FALSE;
    }

    PR_INFO("[ACPI] Parsing SRAT (two-pass dynamic discovery)...\n");

    /* Pass 1：精确统计唯一逻辑节点数与有效内存区间容量 */
    uint32 nr_nodes = 0U;
    uint32 mem_cap  = 0U;
    srat_pass1_count(&nr_nodes, &mem_cap);

    if (nr_nodes == 0U) {
        numa_init_uma_fallback();
        return FALSE;
    }
    if (nr_nodes == NUMA_NO_NODE) {
        PR_ERROR("[NUMA] Detected %d NUMA nodes, collides with NUMA_NO_NODE sentinel!\n", nr_nodes);
        while (1) asm_hlt();
    }

    /* 按实测拓扑精确分配所有动态表 */
    numa_alloc_tables(nr_nodes, mem_cap);

    /* Pass 2：正式填充物理-逻辑映射、CPU 亲和性、内存领土与在线位图 */
    uint32 nr_possible_cpus = cpu_info.nr_possible_cpus;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_SRAT, ACPI_SUBTABLE_TYPE_ANY, srat_entry_header_t, entry) {
        uint32  pnid      = 0U;
        boolean is_mem    = FALSE;
        boolean is_online = FALSE;

        if (!srat_extract_entry(entry, &pnid, &is_mem, &is_online)) {
            continue;
        }

        uint32 logical_node = pnid_to_lnid(pnid);
        if (is_online) {
            numa_set_node_online(logical_node);
        }

        if (entry->type == SRAT_TYPE_LAPIC) {
            const srat_apic_t *apic = (const srat_apic_t *)entry;
            uint32 logical_cpu = cpu_aid_to_lid((uint32)apic->apic_id);
            if (logical_cpu != 0xFFFFFFFFU && logical_cpu < nr_possible_cpus) {
                numa_info.cpuid_to_lnid_table[logical_cpu] = logical_node;
            }
        } else if (entry->type == SRAT_TYPE_MEMORY) {
            const srat_memory_t *mem = (const srat_memory_t *)entry;
            if (numa_info.numa_mem_count < mem_cap) {
                numa_mem_region_t *region = &numa_info.numa_mem_region[numa_info.numa_mem_count];
                region->base            = mem->base_addr;
                region->size            = mem->length;
                region->node_id         = logical_node;
                region->is_hotpluggable = ((mem->flags & 0x02U) != 0U) ? TRUE : FALSE;
                numa_info.numa_mem_count++;
            }
        } else if (entry->type == SRAT_TYPE_X2APIC) {
            const srat_x2apic_t *x2apic = (const srat_x2apic_t *)entry;
            uint32 logical_cpu = cpu_aid_to_lid(x2apic->x2apic_id);
            if (logical_cpu != 0xFFFFFFFFU && logical_cpu < nr_possible_cpus) {
                numa_info.cpuid_to_lnid_table[logical_cpu] = logical_node;
            }
        }
    }

    /* 防御性保障 1：若异常固件把所有条目都只标为 HotPluggable 而未标 Enabled，强制 Node 0 在线 */
    if (numa_info.nr_online_nodes == 0U) {
        PR_WARN("[NUMA] No enabled NUMA node found in SRAT; forcing Node 0 online.\n");
        numa_set_node_online(0U);
    }

    /* 定位首个在线节点，作为未在 SRAT 中声明的孤儿 CPU 的兜底归属节点 */
    uint32 first_online_nid = 0U;
    for (uint32 n = 0U; n < numa_info.nr_possible_nodes; n++) {
        if (numa_node_online(n)) {
            first_online_nid = n;
            break;
        }
    }

    /* 防御性保障 2：检查并兜底绑定未在 SRAT 中出现的 CPU，杜绝下游读取到 NUMA_NO_NODE */
    for (uint32 cpu = 0U; cpu < nr_possible_cpus; cpu++) {
        if (numa_info.cpuid_to_lnid_table[cpu] == NUMA_NO_NODE) {
            PR_WARN("[NUMA] Logical CPU %d missing in SRAT; binding to fallback online Node %d.\n",
                    cpu, first_online_nid);
            numa_info.cpuid_to_lnid_table[cpu] = first_online_nid;
        }
    }

    /* 打印所有逻辑 NID 与物理 NID 的映射关系及在线状态 */
    PR_INFO("[ACPI] SRAT parsing complete. Possible Nodes: %d, Online Nodes: %d.\n",
            numa_info.nr_possible_nodes, numa_info.nr_online_nodes);
    for (uint32 lnid = 0U; lnid < numa_info.nr_possible_nodes; lnid++) {
        PR_INFO("  [NUMA] LNID %d <-> PNID %d (%s)\n",
                lnid,
                numa_info.pnid_table[lnid],
                numa_node_online(lnid) ? "ONLINE" : "OFFLINE");
    }

    return TRUE;
}

/* =========================================================================
 * 2. 解析 SLIT（System Locality Information Table）
 * ========================================================================= */

/**
 * @brief 解析 ACPI SLIT 并消毒覆写动态扁平距离矩阵（无 SLIT 时保留默认 10/20 扁平距离）
 *
 * 工程防线：
 *   1. 除法前置检查 phys_localities <= max_entries / phys_localities，彻底杜绝 64 位乘法溢出；
 *   2. 依据 ACPI 规范消毒距离值：对角线恒强制为 NUMA_LOCAL_DISTANCE (10)，
 *      非对角线若出现非法值 (< 10) 则告警并保留默认值，防止异常 0 值污染降级路由排序；
 *   3. 采用紧凑矩阵逐行打印，避免大节点数下 N*N 行日志刷屏。
 */
static void acpi_parse_slit(void) {
    const slit_t *slit_ptr = (const slit_t *)acpi_get_table(ACPI_SIG_SLIT, 0U);
    if (slit_ptr == NULL) {
        PR_INFO("[ACPI] No SLIT found. Keeping default flat NUMA distances (local=%d, remote=%d).\n",
                NUMA_LOCAL_DISTANCE, NUMA_REMOTE_DISTANCE);
        return;
    }

    const acpi_header_t *header          = &slit_ptr->header;
    uint64               phys_localities = slit_ptr->localities;
    /* SLIT 头部固定 44 字节（sizeof(slit_t) = 36 B 标准头 + 8 B localities） */
    uint64               max_entries     = (header->length > sizeof(slit_t))
                                               ? (uint64)(header->length - (uint32)sizeof(slit_t))
                                               : 0ULL;

    /* 校验矩阵维度合法性及 N*N 无溢出边界 */
    if (phys_localities == 0ULL || max_entries == 0ULL ||
        phys_localities > (max_entries / phys_localities)) {
        PR_WARN("[ACPI] Malformed SLIT table (localities=%ld, payload=%ld B); keeping default distances.\n",
                phys_localities, max_entries);
        return;
    }

    uint32 nr_nodes = numa_info.nr_possible_nodes;

    /* 将稀疏物理 SLIT 压缩映射到紧凑的逻辑二维矩阵，并逐项消毒 */
    for (uint32 log_i = 0U; log_i < nr_nodes; log_i++) {
        uint32 phys_i = lnid_to_pnid(log_i);
        for (uint32 log_j = 0U; log_j < nr_nodes; log_j++) {
            uint32 phys_j = lnid_to_pnid(log_j);

            if ((uint64)phys_i >= phys_localities || (uint64)phys_j >= phys_localities) {
                continue;
            }

            uint64 slit_idx = (uint64)phys_i * phys_localities + (uint64)phys_j;
            uint8  dist     = slit_ptr->entries[slit_idx];
            uint64 dst_idx  = (uint64)log_i * (uint64)nr_nodes + (uint64)log_j;

            if (log_i == log_j) {
                /* 规范要求本节点距离恒为 10 */
                if (dist != NUMA_LOCAL_DISTANCE) {
                    PR_WARN("[SLIT] Invalid self-distance %d on Node %d; forcing %d.\n",
                            (uint32)dist, log_i, NUMA_LOCAL_DISTANCE);
                }
                numa_info.numa_distance[dst_idx] = NUMA_LOCAL_DISTANCE;
            } else {
                /* 规范规定合法距离范围为 10..255，拦截异常 < 10 值防止破坏路由排序 */
                if (dist < NUMA_LOCAL_DISTANCE) {
                    PR_WARN("[SLIT] Invalid distance %d (%d -> %d); keeping default %d.\n",
                            (uint32)dist, log_i, log_j, NUMA_REMOTE_DISTANCE);
                } else {
                    numa_info.numa_distance[dst_idx] = dist;
                }
            }
        }
    }

    /* 紧凑矩阵逐行打印最终生效的逻辑距离表 */
    PR_INFO("[ACPI] SLIT matrix loaded and sanitized (%dx%d):\n", nr_nodes, nr_nodes);
    for (uint32 log_i = 0U; log_i < nr_nodes; log_i++) {
        PR_INFO("  [SLIT] LNode %d:", log_i);
        for (uint32 log_j = 0U; log_j < nr_nodes; log_j++) {
            uint8 d = numa_info.numa_distance[(uint64)log_i * (uint64)nr_nodes + (uint64)log_j];
            color_printk(CYAN,BLACK,""" %d", (uint32)d);
        }
        color_printk(CYAN,BLACK,"\n");
    }
}

/* =========================================================================
 * 3. 清洗与消毒 SRAT 收集到的 NUMA 物理内存区间（排序 + 同属性融合 + 重叠截断）
 * ========================================================================= */

/**
 * @brief 按物理基地址升序排列 numa_mem_region 数组
 */
static void sort_numa_mem_regions(void) {
    uint32             count   = numa_info.numa_mem_count;
    numa_mem_region_t *regions = numa_info.numa_mem_region;

    for (uint32 i = 0U; i < count; i++) {
        for (uint32 j = i + 1U; j < count; j++) {
            if (regions[i].base > regions[j].base) {
                numa_mem_region_t temp = regions[i];
                regions[i] = regions[j];
                regions[j] = temp;
            }
        }
    }
}

/**
 * @brief 原地消毒 NUMA 物理内存区间（剔除空/回绕区间、合并同属性相邻区间、截断跨节点重叠）
 */
static void sanitize_numa_mem_regions(void) {
    if (numa_info.numa_mem_count == 0U || numa_info.numa_mem_region == NULL) {
        return;
    }

    /* 1. 按物理基地址升序排序 */
    sort_numa_mem_regions();

    /* 2. 原地双指针压缩：剔除空区间/回绕区间，融合相邻同属性段，截断跨节点冲突段 */
    uint32             valid_count = 0U;
    numa_mem_region_t *regions     = numa_info.numa_mem_region;

    for (uint32 i = 0U; i < numa_info.numa_mem_count; i++) {
        numa_mem_region_t *curr = &regions[i];
        if (curr->size == 0ULL) {
            continue;
        }

        uint64 curr_end = curr->base + curr->size;
        /* 防御损坏 SRAT 导致 64 位无符号加法回绕 */
        if (curr_end < curr->base) {
            PR_WARN("[NUMA] Dropping wrapped memory region (base=%#lx, size=%#lx, Node %d).\n",
                    curr->base, curr->size, curr->node_id);
            continue;
        }

        if (valid_count > 0U) {
            numa_mem_region_t *prev     = &regions[valid_count - 1U];
            uint64             prev_end = prev->base + prev->size;

            if (curr->base == prev_end &&
                prev->node_id == curr->node_id &&
                prev->is_hotpluggable == curr->is_hotpluggable) {
                /* 紧邻且归属与热插拔属性一致：无缝合并为一个大区间 */
                prev->size = curr_end - prev->base;
                continue;
            }

            if (curr->base < prev_end) {
                PR_WARN("[NUMA] Overlap detected: [%#lx - %#lx] Node %d overlaps with [%#lx - %#lx] Node %d\n",
                        prev->base, prev_end, prev->node_id,
                        curr->base, curr_end, curr->node_id);

                if (prev->node_id == curr->node_id &&
                    prev->is_hotpluggable == curr->is_hotpluggable) {
                    /* 同节点同属性重叠：直接取并集融合 */
                    if (curr_end > prev_end) {
                        prev->size = curr_end - prev->base;
                    }
                    continue;
                } else {
                    /* 跨节点脏数据重叠：保留前段，截断或丢弃后段重叠部分 */
                    if (curr_end > prev_end) {
                        curr->base = prev_end;
                        curr->size = curr_end - curr->base;
                        PR_WARN("       Fixed by truncating current region to [%#lx - %#lx]\n",
                                curr->base, curr_end);
                    } else {
                        PR_WARN("       Fixed by dropping the fully overlapped region.\n");
                        continue;
                    }
                }
            }
        }

        if (valid_count != i) {
            regions[valid_count] = *curr;
        }
        valid_count++;
    }

    numa_info.numa_mem_count = valid_count;

    PR_INFO("[NUMA] Sanitization complete. Valid regions: %d\n", valid_count);
    for (uint32 i = 0U; i < valid_count; i++) {
        PR_INFO("  Region %d: Base %#lx, Size %#lx, Node %d (Hotpluggable: %d)\n",
                i, regions[i].base, regions[i].size,
                regions[i].node_id, (uint32)regions[i].is_hotpluggable);
    }
}

/* =========================================================================
 * 4. NUMA 拓扑解析总入口
 * ========================================================================= */

/**
 * @brief 解析 ACPI SRAT / SLIT 并构建完整动态 NUMA 拓扑（无有效 SRAT 时单节点 UMA 短路返回）
 */
void parse_numa_node(void) {
    if (!acpi_parse_srat()) {
        return; /* 已完成单节点 UMA 兜底，无需再解析 SLIT 与消毒内存区间 */
    }
    acpi_parse_slit();
    sanitize_numa_mem_regions();
    memblock_set_node();                                        //给memblock内存打上numa节点标记
}