#include "../x64/numa_node.h"
#include "../init/acpi_init.h"
#include "../x64/cpu.h"
#include "memblock_init.h"
#include "printk.h"

/* =========================================================================
 * 0. 启动期内存分配与 SRAT 条目解析公共辅助原语
 * ========================================================================= */


/**
 * @brief 统一解析单条 SRAT 记录，提取其物理 Proximity Domain 与属性
 *
 * Pass 1（统计扫描）与 Pass 2（正式填充）共用此解析函数，确保两遍语义完全一致：
 *   - Type 0 (Local APIC)：仅处理 Enabled(Bit 0)，对应节点视为 online；
 *   - Type 1 (Memory)    ：处理 Enabled(Bit 0) 或 HotPluggable(Bit 1)，仅 Enabled 置位 online；
 *   - Type 2 (x2APIC)    ：仅处理 Enabled(Bit 0)，对应节点视为 online。
 *
 * @param entry         当前 SRAT 子条目头部指针
 * @param out_domain    输出：32 位物理 Proximity Domain ID
 * @param out_is_mem    输出：是否为 Type 1 内存区域条目
 * @param out_is_online 输出：该条目是否证明所属节点当前在线（Enabled）
 * @return boolean      条目有效返回 TRUE，忽略或非法返回 FALSE
 */
static boolean srat_extract_entry(const srat_entry_header_t *entry,
                                  uint32  *out_domain,
                                  boolean *out_is_mem,
                                  boolean *out_is_online) {
    if (entry->type == 0) {
        /* Type 0: Local APIC 亲和性条目 */
        if (entry->length < sizeof(srat_apic_t)) return FALSE;
        const srat_apic_t *apic = (const srat_apic_t *)entry;
        if ((apic->flags & 0x01U) == 0U) return FALSE;

        /* 拼装 ACPI 历史遗留切分的 32 位物理 Proximity Domain */
        *out_domain    = (uint32)apic->proximity_domain_lo |
                         ((uint32)apic->proximity_domain_hi[0] << 8) |
                         ((uint32)apic->proximity_domain_hi[1] << 16) |
                         ((uint32)apic->proximity_domain_hi[2] << 24);
        *out_is_mem    = FALSE;
        *out_is_online = TRUE;
        return TRUE;
    }

    if (entry->type == 1) {
        /* Type 1: Memory 亲和性条目（Enabled 或 HotPluggable 均纳入 possible 拓扑） */
        if (entry->length < sizeof(srat_memory_t)) return FALSE;
        const srat_memory_t *mem = (const srat_memory_t *)entry;
        if ((mem->flags & 0x03U) == 0U) return FALSE;

        *out_domain    = mem->proximity_domain;
        *out_is_mem    = TRUE;
        *out_is_online = ((mem->flags & 0x01U) != 0U) ? TRUE : FALSE;
        return TRUE;
    }

    if (entry->type == 2) {
        /* Type 2: x2APIC 亲和性条目 */
        if (entry->length < sizeof(srat_x2apic_t)) return FALSE;
        const srat_x2apic_t *x2apic = (const srat_x2apic_t *)entry;
        if ((x2apic->flags & 0x01U) == 0U) return FALSE;

        *out_domain    = x2apic->proximity_domain;
        *out_is_mem    = FALSE;
        *out_is_online = TRUE;
        return TRUE;
    }

    return FALSE;
}

/**
 * @brief 将稀疏物理 Proximity Domain 映射到紧凑连续的逻辑 Node ID（0 .. nr_possible_nodes - 1）
 *
 * @param phys_domain      32 位物理 Proximity Domain ID
 * @param registered_nodes 当前已注册的逻辑节点计数指针（不超过 nr_possible_nodes）
 * @return uint32          对应的逻辑 NUMA 节点 ID
 */
static uint32 get_or_create_logical_node(uint32 phys_domain, uint32 *registered_nodes) {
    uint32  count = *registered_nodes;
    uint32 *table = numa_info.phys_domain_table;

    for (uint32 i = 0U; i < count; i++) {
        if (table[i] == phys_domain) {
            return i;
        }
    }

    if (count >= numa_info.nr_possible_nodes || count == NUMA_NO_NODE) {
        PR_ERROR("[NUMA] Logical node overflow (registered=%d, possible=%d)\n",
                 count, numa_info.nr_possible_nodes);
        while (1) asm_hlt();
    }

    table[count] = phys_domain;
    (*registered_nodes)++;
    return count;
}

/**
 * @brief 仅用于 SLIT 解析时，将逻辑 Node ID 反查回物理 Proximity Domain
 *
 * @param logical_node 逻辑 NUMA 节点 ID
 * @return uint32      对应的 32 位物理 Proximity Domain，越界返回 0xFFFFFFFFU
 */
static uint32 logical_node_to_phys_domain(uint32 logical_node) {
    if (logical_node >= numa_info.nr_possible_nodes ||
        numa_info.phys_domain_table == NULL) {
        return 0xFFFFFFFFU;
    }
    return numa_info.phys_domain_table[logical_node];
}


/**
 * @brief 按精确拓扑尺寸一次性从 memblock 分配所有动态 NUMA 元数据表并设置安全初值
 *
 * 内存布局（单次 64 B 对齐分配 + 8 B 对齐原地切片，零碎片、无中转函数）：
 *   [online_bitmap] -> [numa_mem_region] -> [cpu_lid_to_numa_map] -> [phys_domain_table] -> [numa_distance]
 *
 * 初始化后的默认状态：
 *   - online_bitmap / numa_mem_region 全 0（由后续 SRAT/UMA 逻辑按实测填充）；
 *   - cpu_lid_to_numa_map 全填 NUMA_NO_NODE (0xFFFFFFFFU)；
 *   - phys_domain_table 全填 0xFFFFFFFFU；
 *   - numa_distance 初始化为默认扁平拓扑（对角线 10，其余 20），即使无 SLIT 表也立即可用。
 *
 * @param nr_nodes 系统可能存在的逻辑 NUMA 节点总数（>= 1 且 < NUMA_NO_NODE）
 * @param mem_cap  待分配的 numa_mem_region 数组容量（可为 0）
 */
static void numa_alloc_tables(uint32 nr_nodes, uint32 mem_cap) {
    uint32 nr_cpus      = (cpu_info.nr_possible_cpus > 0U) ? cpu_info.nr_possible_cpus : 1U;
    uint32 bitmap_words = (uint32)(((uint64)nr_nodes + 63ULL) >> 6);

    numa_info.nr_possible_nodes = nr_nodes;
    numa_info.nr_online_nodes   = 0U;
    numa_info.numa_mem_count    = 0U;

    /* 1. 计算 5 张子表各自的字节大小 */
    uint64 bitmap_bytes  = (uint64)bitmap_words * sizeof(uint64);
    uint64 mem_reg_bytes = (mem_cap > 0U) ? ((uint64)mem_cap * sizeof(numa_mem_region_t)) : 0ULL;
    uint64 cpu_map_bytes = (uint64)nr_cpus * sizeof(uint32);
    uint64 domain_bytes  = (uint64)nr_nodes * sizeof(uint32);
    uint64 dist_bytes    = (uint64)nr_nodes * (uint64)nr_nodes * sizeof(uint8);

    /* 2. 按 8 字节对齐累加各表偏移并计算总字节数（尾端向上对齐至 64 B 缓存行） */
    uint64 off_bitmap  = 0ULL;
    uint64 off_mem_reg = align_up(off_bitmap  + bitmap_bytes,  8ULL);
    uint64 off_cpu_map = align_up(off_mem_reg + mem_reg_bytes, 8ULL);
    uint64 off_domain  = align_up(off_cpu_map + cpu_map_bytes, 8ULL);
    uint64 off_dist    = align_up(off_domain  + domain_bytes,  8ULL);
    uint64 total_bytes = align_up(off_dist    + dist_bytes,    64ULL);

    /* 3. 向 memblock 一次性申请连续物理内存并整体清零 */
    uint64 pa = memblock_zalloc(total_bytes, 8);
    if (pa == 0ULL) {
        PR_ERROR("PANIC: [NUMA] OOM allocating metadata tables (%lu bytes)\n", total_bytes);
        while (1) asm_hlt();
    }

    uint8 *base = (uint8 *)pa_to_va(pa);

    /* 4. 原地切片挂载 5 张子表指针（online_bitmap 与 numa_mem_region 已随整体清零就绪） */
    numa_info.online_bitmap       = (uint64 *)(base + off_bitmap);
    numa_info.numa_mem_region     = (mem_cap > 0U) ? (numa_mem_region_t *)(base + off_mem_reg) : NULL;
    numa_info.cpu_lid_to_numa_map = (uint32 *)(base + off_cpu_map);
    numa_info.phys_domain_table   = (uint32 *)(base + off_domain);
    numa_info.numa_distance       = (uint8  *)(base + off_dist);

    /* 5. 填充非零安全初值 */
    for (uint32 i = 0U; i < nr_cpus; i++) {
        numa_info.cpu_lid_to_numa_map[i] = NUMA_NO_NODE;
    }

    for (uint32 i = 0U; i < nr_nodes; i++) {
        numa_info.phys_domain_table[i] = 0xFFFFFFFFU;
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
 * cpu_lid_to_numa_map / numa_distance 均合法非空的统一不变量。
 */
static void numa_init_uma_fallback(void) {
    PR_INFO("[ACPI] No valid SRAT topology found. Falling back to single-node UMA (Node 0).\n");

    numa_alloc_tables(1U, 0U);
    numa_info.phys_domain_table[0] = 0U;
    numa_set_node_online(0U);

    uint32 nr_cpus = (cpu_info.nr_possible_cpus > 0U) ? cpu_info.nr_possible_cpus : 1U;
    for (uint32 i = 0U; i < nr_cpus; i++) {
        numa_info.cpu_lid_to_numa_map[i] = 0U;
    }
}

/* =========================================================================
 * 1. 两遍扫描解析 SRAT（System Resource Affinity Table）
 * ========================================================================= */

/**
 * @brief SRAT Pass 1：只读预扫描，零临时数组统计精确的唯一节点数与内存区间数
 *
 * 利用 SRAT 表自身规模极小（通常几十条记录）的特点，通过前向比对已遍历条目去重，
 * 彻底消除编译期固定缓冲区与最大节点数硬编码。
 *
 * @param start          SRAT 条目区起始地址（头部 + 48 B）
 * @param end            SRAT 表末尾边界地址
 * @param out_node_count 输出：唯一物理 Proximity Domain 总数（即 nr_possible_nodes）
 * @param out_mem_count  输出：有效 Type 1 内存区域条目总数
 */
static void srat_pass1_count(const uint8 *start, const uint8 *end,
                             uint32 *out_node_count, uint32 *out_mem_count) {
    uint32 unique_nodes = 0U;
    uint32 mem_regions  = 0U;

    const uint8 *cursor = start;
    while (cursor + sizeof(srat_entry_header_t) <= end) {
        const srat_entry_header_t *entry = (const srat_entry_header_t *)cursor;
        if (entry->length < sizeof(srat_entry_header_t) || cursor + entry->length > end) {
            break;
        }

        uint32  domain    = 0U;
        boolean is_mem    = FALSE;
        boolean is_online = FALSE;
        if (srat_extract_entry(entry, &domain, &is_mem, &is_online)) {
            if (is_mem) {
                mem_regions++;
            }

            /* 向前扫描 [start, cursor) 检查该 phys_domain 是否已计过数 afaqa*/
            boolean seen = FALSE;
            const uint8 *scan = start;
            while (scan < cursor) {
                const srat_entry_header_t *prev = (const srat_entry_header_t *)scan;
                uint32  prev_domain = 0U;
                boolean prev_mem    = FALSE;
                boolean prev_online = FALSE;
                if (srat_extract_entry(prev, &prev_domain, &prev_mem, &prev_online) &&
                    prev_domain == domain) {
                    seen = TRUE;
                    break;
                }
                scan += prev->length;
            }

            if (!seen) {
                unique_nodes++;
            }
        }

        cursor += entry->length;
    }

    *out_node_count = unique_nodes;
    *out_mem_count  = mem_regions;
}

/**
 * @brief 解析 ACPI SRAT，完成动态内存分配、CPU/内存亲和性绑定与在线位图置位
 */
static void acpi_parse_srat(void) {
    srat_t *srat_ptr = acpi_get_table(ACPI_SIG_SRAT, 0);
    if (srat_ptr == NULL) {
        numa_init_uma_fallback();
        return;
    }

    acpi_header_t *header = (acpi_header_t *)srat_ptr;
    if (header->length <= 48U) {
        numa_init_uma_fallback();
        return;
    }

    PR_INFO("[ACPI] Parsing SRAT (two-pass dynamic discovery)...\n");

    /* SRAT 头部固定偏移 48 字节（Standard ACPI Header 36 B + Reserved 12 B） */
    const uint8 *start = (const uint8 *)srat_ptr + 48;
    const uint8 *end   = (const uint8 *)srat_ptr + header->length;

    /* Pass 1：精确统计逻辑节点数与内存区间容量 */
    uint32 nr_nodes = 0U;
    uint32 mem_cap  = 0U;
    srat_pass1_count(start, end, &nr_nodes, &mem_cap);

    if (nr_nodes == 0U) {
        numa_init_uma_fallback();
        return;
    }
    if (nr_nodes == NUMA_NO_NODE) {
        PR_ERROR("[NUMA] Detected %d NUMA nodes, collides with NUMA_NO_NODE sentinel!\n", nr_nodes);
        while (1) asm_hlt();
    }

    /* 按实测拓扑精确分配所有动态表 */
    numa_alloc_tables(nr_nodes, mem_cap);

    /* Pass 2：正式填充物理-逻辑映射、CPU 绑定、内存领土与在线位图 */
    uint32 registered_nodes = 0U;
    uint32 nr_possible_cpus = cpu_info.nr_possible_cpus;
    const uint8 *cursor = start;

    while (cursor + sizeof(srat_entry_header_t) <= end) {
        const srat_entry_header_t *entry = (const srat_entry_header_t *)cursor;
        if (entry->length < sizeof(srat_entry_header_t) || cursor + entry->length > end) {
            break;
        }

        uint32  phys_domain = 0U;
        boolean is_mem      = FALSE;
        boolean is_online   = FALSE;

        if (srat_extract_entry(entry, &phys_domain, &is_mem, &is_online)) {
            uint32 logical_node = get_or_create_logical_node(phys_domain, &registered_nodes);
            if (is_online) {
                numa_set_node_online(logical_node);
            }

            if (entry->type == 0) {
                const srat_apic_t *apic = (const srat_apic_t *)entry;
                uint32 logical_cpu = cpu_aid_to_lid(apic->apic_id);
                if (logical_cpu != 0xFFFFFFFFU && logical_cpu < nr_possible_cpus) {
                    numa_info.cpu_lid_to_numa_map[logical_cpu] = logical_node;
                }
            } else if (entry->type == 1) {
                const srat_memory_t *mem = (const srat_memory_t *)entry;
                if (numa_info.numa_mem_count < mem_cap) {
                    numa_mem_region_t *region = &numa_info.numa_mem_region[numa_info.numa_mem_count];
                    region->base            = mem->base_addr;
                    region->size            = mem->length;
                    region->node_id         = logical_node;
                    region->is_hotpluggable = ((mem->flags & 0x02U) != 0U) ? TRUE : FALSE;
                    numa_info.numa_mem_count++;
                }
            } else if (entry->type == 2) {
                const srat_x2apic_t *x2apic = (const srat_x2apic_t *)entry;
                uint32 logical_cpu = cpu_aid_to_lid(x2apic->x2apic_id);
                if (logical_cpu != 0xFFFFFFFFU && logical_cpu < nr_possible_cpus) {
                    numa_info.cpu_lid_to_numa_map[logical_cpu] = logical_node;
                }
            }
        }

        cursor += entry->length;
    }

    /* 防御性保障：若异常固件把所有条目都只标为 HotPluggable 而未标 Enabled，强制 Node 0 在线 */
    if (numa_info.nr_online_nodes == 0U) {
        PR_WARN("[NUMA] No enabled NUMA node found in SRAT; forcing Node 0 online.\n");
        numa_set_node_online(0U);
    }

    PR_INFO("[ACPI] SRAT parsing complete. Possible Nodes: %d, Online Nodes: %d.\n",
            numa_info.nr_possible_nodes, numa_info.nr_online_nodes);
}

/* =========================================================================
 * 2. 解析 SLIT（System Locality Information Table）
 * ========================================================================= */

/**
 * @brief 解析 ACPI SLIT 并覆写动态扁平距离矩阵（无 SLIT 时保留默认 10/20 扁平距离）
 */
static void acpi_parse_slit(void) {
    slit_t *slit_ptr = acpi_get_table(ACPI_SIG_SLIT, 0);
    if (slit_ptr == NULL) {
        PR_INFO("[ACPI] No SLIT found. Keeping default flat NUMA distances (local=%d, remote=%d).\n",
                NUMA_LOCAL_DISTANCE, NUMA_REMOTE_DISTANCE);
        return;
    }

    acpi_header_t *header = (acpi_header_t *)slit_ptr;
    uint64 phys_localities = slit_ptr->localities;
    /* SLIT 头部固定 44 字节（Standard ACPI Header 36 B + uint64 localities 8 B） */
    uint64 max_entries = (header->length > 44U) ? (uint64)(header->length - 44U) : 0ULL;

    if (phys_localities == 0ULL || max_entries == 0ULL) {
        PR_WARN("[ACPI] Malformed SLIT table (localities=%lu, len=%d); keeping default distances.\n",
                phys_localities, header->length);
        return;
    }

    uint32 nr_nodes = numa_info.nr_possible_nodes;

    /* 遍历所有逻辑节点对，将稀疏物理 SLIT 压缩存入紧凑的一维逻辑矩阵 */
    for (uint32 log_i = 0U; log_i < nr_nodes; log_i++) {
        uint32 phys_i = logical_node_to_phys_domain(log_i);
        for (uint32 log_j = 0U; log_j < nr_nodes; log_j++) {
            uint32 phys_j = logical_node_to_phys_domain(log_j);

            if ((uint64)phys_i >= phys_localities || (uint64)phys_j >= phys_localities) {
                continue;
            }

            uint64 slit_idx = (uint64)phys_i * phys_localities + (uint64)phys_j;
            if (slit_idx >= max_entries) {
                continue;
            }

            uint8 dist = slit_ptr->entries[slit_idx];
            numa_info.numa_distance[(uint64)log_i * (uint64)nr_nodes + (uint64)log_j] = dist;

            PR_INFO("  [SLIT] Logical Node %d -> Node %d : Distance %d\n", log_i, log_j, dist);
        }
    }

    PR_INFO("[ACPI] SLIT matrix loaded and compacted successfully (%dx%d).\n", nr_nodes, nr_nodes);
}

/* =========================================================================
 * 3. 清洗与消毒 SRAT 收集到的 NUMA 物理内存区间（排序 + 同属性融合 + 重叠截断）
 * ========================================================================= */

static void sort_numa_mem_regions(void) {
    uint32 count = numa_info.numa_mem_count;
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

static void sanitize_numa_mem_regions(void) {
    if (numa_info.numa_mem_count == 0U || numa_info.numa_mem_region == NULL) {
        return;
    }

    /* 1. 按物理基地址升序排序 */
    sort_numa_mem_regions();

    /* 2. 原地双指针压缩：剔除空区间、融合同节点同属性相邻/重叠区间、截断跨节点冲突区间 */
    uint32 valid_count = 0U;
    numa_mem_region_t *regions = numa_info.numa_mem_region;

    for (uint32 i = 0U; i < numa_info.numa_mem_count; i++) {
        numa_mem_region_t *curr = &regions[i];
        if (curr->size == 0ULL) continue;

        uint64 curr_end = curr->base + curr->size;

        if (valid_count > 0U) {
            numa_mem_region_t *prev = &regions[valid_count - 1U];
            uint64 prev_end = prev->base + prev->size;

            if (curr->base == prev_end &&
                prev->node_id == curr->node_id &&
                prev->is_hotpluggable == curr->is_hotpluggable) {
                /* 正常紧邻且归属与热插拔属性一致：无缝合并为一个大区间 */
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
                regions[i].node_id, regions[i].is_hotpluggable);
    }
}

/* =========================================================================
 * 4. NUMA 拓扑解析总入口
 * ========================================================================= */

void parse_numa_node(void) {
    acpi_parse_srat();
    acpi_parse_slit();
    sanitize_numa_mem_regions();
}