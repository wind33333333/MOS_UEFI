#include "acpi_init.h"
#include "memblock_init.h"
#include "moslib.h"
#include "../x64/msr.h"
#include "printk.h"
#include "../x64/cpu.h"


// =========================================================================
// 1. AMD 版的 "CPUID 0x16"：仅用于读取 P-State 0 填充基础主频 (单位: MHz)
// =========================================================================
static inline uint32 amd_get_pstate0_mhz(void) {
    uint32 eax, ebx, ecx, edx;
    asm_cpuid(0x01, &eax, &ebx, &ecx, &edx);

    // 虚拟机环境下跳过物理电源 MSR 读取
    if (ecx & (1U << 31)) {
        return 0;
    }

    uint32 base_family = (eax >> 8) & 0x0F;
    uint32 ext_family  = (eax >> 20) & 0xFF;
    uint32 family      = (base_family == 0x0F) ? (base_family + ext_family) : base_family;

    if (family == 0x17 || family == 0x19) {
        // Zen 1 ~ Zen 4
        uint64 msr_val = asm_rdmsr(AMD_PSTATE_DEF_0_MSR);
        if (msr_val & (1ULL << 63)) {
            uint32 fid    = (uint32)(msr_val & 0xFF);
            uint32 dfs_id = (uint32)((msr_val >> 8) & 0x3F);
            if (fid != 0 && dfs_id != 0) {
                return (fid * 200) / dfs_id;
            }
        }
    } else if (family == 0x1A) {
        // Zen 5
        uint64 msr_val = asm_rdmsr(AMD_PSTATE_DEF_0_MSR);
        if (msr_val & (1ULL << 63)) {
            return (uint32)(msr_val & 0xFFF) * 5;
        }
    }
    return 0;
}



// =========================================================================
// 3. 采集并填充cpu型号信息
// =========================================================================
static inline void get_cpu_model_info(void) {
    uint32 max_basic_leaf = 0, max_ext_leaf = 0;
    uint32 ebx, ecx, edx;

    cpu_model_t *cpu_model = &cpu_info.model;

    // 1. 获取厂商名称 & max_basic_leaf
    asm_cpuid(0, &max_basic_leaf,
                 (uint32 *)&cpu_model->manufacturer_name[0],
                 (uint32 *)&cpu_model->manufacturer_name[8],
                 (uint32 *)&cpu_model->manufacturer_name[4]);
    cpu_model->manufacturer_name[12] = '\0';

    // 2. 获取 CPU 型号字符串
    asm_cpuid(0x80000000, &max_ext_leaf, &ebx, &ecx, &edx);
    if (max_ext_leaf >= 0x80000004) {
        asm_cpuid(0x80000002, (uint32 *)&cpu_model->model_name[0],  (uint32 *)&cpu_model->model_name[4],
                              (uint32 *)&cpu_model->model_name[8],  (uint32 *)&cpu_model->model_name[12]);
        asm_cpuid(0x80000003, (uint32 *)&cpu_model->model_name[16], (uint32 *)&cpu_model->model_name[20],
                              (uint32 *)&cpu_model->model_name[24], (uint32 *)&cpu_model->model_name[28]);
        asm_cpuid(0x80000004, (uint32 *)&cpu_model->model_name[32], (uint32 *)&cpu_model->model_name[36],
                              (uint32 *)&cpu_model->model_name[40], (uint32 *)&cpu_model->model_name[44]);
        cpu_model->model_name[48] = '\0';
    } else {
        cpu_model->model_name[0] = '\0';
    }

    // 3. 获取处理器标称频率 (Intel 走 0x16，AMD 走 P-State 0 MSR)
    if (max_basic_leaf >= 0x16) {
        asm_cpuid(0x16, &cpu_model->fundamental_mhz, &cpu_model->maximum_mhz, &cpu_model->bus_mhz, &edx);
    } else {
        cpu_model->fundamental_mhz = 0;
        cpu_model->maximum_mhz     = 0;
        cpu_model->bus_mhz         = 0;
    }

    if (cpu_model->fundamental_mhz == 0 && cpu_model->manufacturer_name[0] == 'A') {
        cpu_model->fundamental_mhz = amd_get_pstate0_mhz();
        cpu_model->maximum_mhz     = cpu_model->fundamental_mhz;
        cpu_model->bus_mhz         = (cpu_model->fundamental_mhz != 0) ? 100 : 0;
    }

}


/* =========================================================================
 * 内部辅助 3：判定 MADT 处理器条目是否应计入 nr_possible_cpus
 * 规则：
 *   1) 符合 ACPI 6.3+ 规范：Enabled (Bit 0) 或 Online Capable (Bit 1) 置位 -> 有效；
 *   2) 兼容 QEMU 等虚拟化平台：MADT 版本 < 5 (早于 ACPI 6.3) 时，未插入的热插拔槽位
 *      flags 固定为 0，仅在虚拟化 Guest 环境下放行并视作可热插拔预留槽位；
 *   3) 物理真机上 flags == 0 一律视为 BIOS 屏蔽核或空插槽占位项，严格丢弃。
 * ========================================================================= */
static inline boolean madt_cpu_is_possible(uint32 flags, uint8 madt_rev, boolean is_guest) {
    if (MADT_LAPIC_IS_USABLE(flags)) {
        return TRUE;
    }
    if (is_guest && madt_rev < 5) {
        return TRUE;
    }
    return FALSE;
}

/* =========================================================================
 * 内部辅助 4：解析单条 MADT 处理器条目 (统一处理 Type 0 与 Type 9)
 * 说明：同时过滤非法广播/占位 APIC ID (Type 0 的 0xFF、Type 9 的 0xFFFFFFFF)。
 * ========================================================================= */
static boolean madt_extract_cpu_entry(const madt_header_t *hdr,
                                      uint8   madt_rev,
                                      boolean is_guest,
                                      uint32 *out_apic_id,
                                      uint32 *out_acpi_uid,
                                      uint8  *out_hw_flags) {
    if (hdr->type == MADT_TYPE_X2APIC) {
        if (hdr->length < sizeof(x2apic_entry_t)) {
            return FALSE;
        }
        const x2apic_entry_t *ent = (const x2apic_entry_t *)hdr;

        /* 拦截非法占位/广播 x2APIC ID */
        if (ent->x2apic_id == 0xFFFFFFFFU) {
            return FALSE;
        }
        if (!madt_cpu_is_possible(ent->flags, madt_rev, is_guest)) {
            return FALSE;
        }

        uint8 hw_flags = CPU_HW_FLAG_X2APIC;
        if (ent->flags & MADT_LAPIC_FLAG_ENABLED) {
            hw_flags |= CPU_HW_FLAG_PRESENT;
        }
        /* 若显式置位 Bit 1，或经由 Guest 旧版 MADT 兼容规则放行的离线槽位，均标为可热插拔 */
        if ((ent->flags & MADT_LAPIC_FLAG_ONLINE_CAPABLE) || !(ent->flags & MADT_LAPIC_FLAG_ENABLED)) {
            hw_flags |= CPU_HW_FLAG_ONLINE_CAPABLE;
        }

        *out_apic_id  = ent->x2apic_id;
        *out_acpi_uid = ent->processor_id;
        *out_hw_flags = hw_flags;
        return TRUE;
    }

    if (hdr->type == MADT_TYPE_LAPIC) {
        if (hdr->length < sizeof(apic_entry_t)) {
            return FALSE;
        }
        const apic_entry_t *ent = (const apic_entry_t *)hdr;

        /* 拦截传统 xAPIC 广播/无效占位 ID (0xFF) */
        if (ent->apic_id == 0xFFU) {
            return FALSE;
        }
        if (!madt_cpu_is_possible(ent->flags, madt_rev, is_guest)) {
            return FALSE;
        }

        uint8 hw_flags = 0;
        if (ent->flags & MADT_LAPIC_FLAG_ENABLED) {
            hw_flags |= CPU_HW_FLAG_PRESENT;
        }
        if ((ent->flags & MADT_LAPIC_FLAG_ONLINE_CAPABLE) || !(ent->flags & MADT_LAPIC_FLAG_ENABLED)) {
            hw_flags |= CPU_HW_FLAG_ONLINE_CAPABLE;
        }

        *out_apic_id  = ent->apic_id;
        *out_acpi_uid = ent->processor_id;
        *out_hw_flags = hw_flags;
        return TRUE;
    }

    return FALSE;
}

/* =========================================================================
 * 内部辅助 5：判断在当前 MADT 指针之前是否已出现过相同的 ACPI Processor UID
 * 说明：用于 Pass 1 零额外内存开销地完成 Type 0 / Type 9 去重计数。
 * ========================================================================= */
static boolean madt_uid_seen_before(const madt_header_t *first,
                                    const madt_header_t *limit,
                                    uint8   madt_rev,
                                    boolean is_guest,
                                    uint32  target_uid) {
    const madt_header_t *scan = first;
    while ((uint64)scan + sizeof(madt_header_t) <= (uint64)limit) {
        if (scan->length < sizeof(madt_header_t) || (uint64)scan + scan->length > (uint64)limit) {
            break;
        }
        uint32 tmp_apic = 0, tmp_uid = 0;
        uint8  tmp_flags = 0;
        if (madt_extract_cpu_entry(scan, madt_rev, is_guest, &tmp_apic, &tmp_uid, &tmp_flags)) {
            if (tmp_uid == target_uid) {
                return TRUE;
            }
        }
        scan = (const madt_header_t *)((uint64)scan + scan->length);
    }
    return FALSE;
}

/* 向上对齐到 64 字节缓存行边界，隔离只读映射表与可写在线位图防止伪共享 */
//#define CPU_TOPO_ALIGN64(size)  (((uint64)(size) + 63ULL) & ~63ULL)

/* =========================================================================
 * 内部辅助 6：通过 memblock 按需逐表分配 5 个动态拓扑数组并初始化
 *   - 常规只读表（core / logicid_to_apicid / possible_mask / present_mask）按 8 B 对齐；
 *   - 高频并发写表（online_mask）按 64 B 缓存行对齐，避免 AP 并发上线时与相邻数据伪共享。
 * ========================================================================= */
static uint64 cpu_info_alloc_tables(uint32 nr_possible) {
    uint64 mask_bytes = (uint64)CPUMASK_WORDS_FOR(nr_possible) * sizeof(uint64);
    uint64 sz_hw      = (uint64)nr_possible * sizeof(cpu_core_t);
    uint64 sz_lid2aid = (uint64)nr_possible * sizeof(uint32);

    uint64 pa_hw       = memblock_zalloc(sz_hw,      8ULL);
    uint64 pa_lid2aid  = memblock_zalloc(sz_lid2aid, 8ULL);
    uint64 pa_possible = memblock_zalloc(mask_bytes, 8ULL);
    uint64 pa_present  = memblock_zalloc(mask_bytes, 8ULL);
    uint64 pa_online   = memblock_zalloc(mask_bytes, 8ULL);

    if (pa_hw == 0ULL || pa_lid2aid == 0ULL ||
        pa_possible == 0ULL || pa_present == 0ULL || pa_online == 0ULL) {
        PR_ERROR("PANIC: [CPU] memblock_zalloc failed for topology tables (nr_possible=%u)!\n",
                 nr_possible);
        while (1) asm_hlt();
        }

    cpu_info.core              = (cpu_core_t *)pa_to_va(pa_hw);
    cpu_info.logicid_to_apicid = (uint32     *)pa_to_va(pa_lid2aid);
    cpu_info.possible_mask     = (uint64     *)pa_to_va(pa_possible);
    cpu_info.present_mask      = (uint64     *)pa_to_va(pa_present);
    cpu_info.online_mask       = (uint64     *)pa_to_va(pa_online);

    /* 将逻辑核号 -> APIC ID 查表数组初始化为无效哨兵 */
    for (uint32 i = 0U; i < nr_possible; i++) {
        cpu_info.logicid_to_apicid[i] = CPU_INVALID_ID;
    }

    return sz_hw + sz_lid2aid + mask_bytes * 3ULL;
}

/* =========================================================================
 * 核心入口：解析 ACPI MADT，动态分配内存、统计三项核心数并建立完整拓扑
 * 流程：
 *   Pass 1 -> 去重扫描 MADT，统计无上限的精确可能核数 cap_possible
 *   Alloc  -> 通过 memblock 一次性动态分配 5 个拓扑与位图数组
 *   Pass 2 -> 线性填充 cpu_hw[]、合并 Type 0 / Type 9 标志位，实时统计：
 *               1) nr_possible_cpus (全部可用与热插拔预留槽位)
 *               2) nr_present_cpus  (仅统计 Enabled == 1，去重不重复累加)
 *               3) nr_online_cpus   (启动阶段初始化为 1，对应当前运行的 BSP)
 *             并将 BSP 固定交换至 logical_id == 0，同步写入三张动态位图与映射表
 *   Pass 3 -> 绑定 Type 4 / Type 10 NMI LINT 引脚配置
 * ========================================================================= */
void parse_cpu_info(void) {

    get_cpu_model_info();   //获取cpu型号

    madt_t *madt = acpi_get_table(ACPI_SIG_APIC, 0);
    if (!madt) {
        PR_ERROR("[CPU] No ACPI MADT table found!\n");
        while (1) asm_hlt();
    }

    uint64         madt_end   = (uint64)madt + madt->acpi_header.length;
    uint8          madt_rev   = madt->acpi_header.revision;
    boolean        is_guest   = cpu_in_hypervisor();
    madt_header_t *madt_first = (madt_header_t *)&madt->entry;
    madt_header_t *cur        = NULL;

    /* 读取当前正在执行初始化的 BSP 硬件 APIC ID */
    uint32 bsp_apic_id = asm_rdmsr(APIC_ID_MSR);

    /* =====================================================================
     * Pass 1：扫描 MADT 去重统计最大可能核数 (无编译期硬上限截断)
     * ===================================================================== */
    uint32 cap_possible = 0;

    cur = madt_first;
    while ((uint64)cur + sizeof(madt_header_t) <= madt_end) {
        if (cur->length < sizeof(madt_header_t) || (uint64)cur + cur->length > madt_end) {
            break; /* 防御损坏表项导致死循环或越界读 */
        }

        uint32 hw_apic_id = 0, acpi_uid = 0;
        uint8  hw_flags   = 0;
        if (madt_extract_cpu_entry(cur, madt_rev, is_guest, &hw_apic_id, &acpi_uid, &hw_flags)) {
            if (!madt_uid_seen_before(madt_first, cur, madt_rev, is_guest, acpi_uid)) {
                cap_possible++;
            }
        }
        cur = (madt_header_t *)((uint64)cur + cur->length);
    }

    if (cap_possible == 0) {
        PR_ERROR("[CPU] No usable CPU entry found in MADT (rev=%d, guest=%d)!\n",
                 madt_rev, is_guest);
        while (1) asm_hlt();
    }

    /* 按精确核数通过 memblock 动态分配 5 个拓扑与掩码数组 */
    uint64 alloc_bytes = cpu_info_alloc_tables(cap_possible);

    /* =====================================================================
     * Pass 2：线性紧凑填充并去重，同时精确统计 nr_possible / nr_present / nr_online
     * ===================================================================== */
    uint32 filled      = 0;
    uint32 present_cnt = 0;

    cur = madt_first;
    while ((uint64)cur + sizeof(madt_header_t) <= madt_end) {
        if (cur->length < sizeof(madt_header_t) || (uint64)cur + cur->length > madt_end) {
            break;
        }

        uint32 hw_apic_id = 0, acpi_uid = 0;
        uint8  hw_flags   = 0;
        if (madt_extract_cpu_entry(cur, madt_rev, is_guest, &hw_apic_id, &acpi_uid, &hw_flags)) {
            boolean duplicate = FALSE;
            for (uint32 i = 0; i < filled; i++) {
                if (cpu_info.core[i].acpi_proc_id == acpi_uid) {
                    duplicate = TRUE;
                    uint8 old_flags = cpu_info.core[i].flags;

                    /* 同一 UID 同时存在 Type 0 与 Type 9 时，强制采用 Type 9 的 32 位 x2APIC ID */
                    if (hw_flags & CPU_HW_FLAG_X2APIC) {
                        cpu_info.core[i].apic_id = hw_apic_id;
                    }
                    cpu_info.core[i].flags |= hw_flags;

                    /* 仅在首次置位 PRESENT 时累加，防止 Type 0/9 合并时重复计数 */
                    if (!(old_flags & CPU_HW_FLAG_PRESENT) && (hw_flags & CPU_HW_FLAG_PRESENT)) {
                        present_cnt++;
                    }
                    break;
                }
            }

            if (!duplicate && filled < cap_possible) {
                cpu_info.core[filled].apic_id      = hw_apic_id;
                cpu_info.core[filled].acpi_proc_id = acpi_uid;
                cpu_info.core[filled].lint_nmi     = 0xFF; /* 默认未配置 NMI */
                cpu_info.core[filled].flags        = hw_flags;
                if (hw_flags & CPU_HW_FLAG_PRESENT) {
                    present_cnt++;
                }
                filled++;
            }
        }
        cur = (madt_header_t *)((uint64)cur + cur->length);
    }

    /* 强制保证当前运行的 BSP 固定占据 logical_id == 0 */
    boolean bsp_found = FALSE;
    for (uint32 i = 0; i < filled; i++) {
        if (cpu_info.core[i].apic_id == bsp_apic_id) {
            if (i != 0) {
                cpu_core_t tmp       = cpu_info.core[0];
                cpu_info.core[0] = cpu_info.core[i];
                cpu_info.core[i] = tmp;
            }
            bsp_found = TRUE;
            break;
        }
    }
    if (!bsp_found) {
        PR_INFO("[CPU][WARN] BSP APIC ID %d not matched in MADT, keeping slot 0 as BSP.\n",
                bsp_apic_id);
    }

    /* 兜底校验：正在运行的 BSP 必然处于 present 状态 */
    if (!(cpu_info.core[0].flags & CPU_HW_FLAG_PRESENT)) {
        cpu_info.core[0].flags |= CPU_HW_FLAG_PRESENT;
        present_cnt++;
    }

    /* 锁定扫描统计出的三项核数 (当前仅 BSP 一颗核在线，AP 唤醒后由 cpu_mark_online 递增) */
    cpu_info.nr_possible_cpus = filled;
    cpu_info.nr_present_cpus  = present_cnt;
    cpu_info.nr_online_cpus   = 1;

    /* 编排连续 logical_id，同步写入查表数组与三张动态 cpumask */
    for (uint32 i = 0; i < cpu_info.nr_possible_cpus; i++) {
        cpu_info.core[i].logical_id     = i;
        cpu_info.logicid_to_apicid[i] = cpu_info.core[i].apic_id;

        cpumask_set_cpu(cpu_info.possible_mask, i);
        if (cpu_info.core[i].flags & CPU_HW_FLAG_PRESENT) {
            cpumask_set_cpu(cpu_info.present_mask, i);
        }
    }
    /* 标记 BSP (logical_id == 0) 在线 */
    cpumask_set_cpu(cpu_info.online_mask, 0);

    /* =====================================================================
     * Pass 3：挂载 Local APIC (Type 4) 与 x2APIC (Type 10) NMI LINT 引脚配置
     * ===================================================================== */
    cur = madt_first;
    while ((uint64)cur + sizeof(madt_header_t) <= madt_end) {
        if (cur->length < sizeof(madt_header_t) || (uint64)cur + cur->length > madt_end) {
            break;
        }

        if (cur->type == MADT_TYPE_LAPIC_NMI && cur->length >= sizeof(apic_nmi_entry_t)) {
            apic_nmi_entry_t *ent = (apic_nmi_entry_t *)cur;
            if (ent->apic_id == 0xFFU) {
                for (uint32 i = 0; i < cpu_info.nr_possible_cpus; i++) {
                    cpu_info.core[i].lint_nmi = ent->lint;
                }
            } else {
                for (uint32 i = 0; i < cpu_info.nr_possible_cpus; i++) {
                    if (cpu_info.core[i].acpi_proc_id == ent->apic_id ||
                        cpu_info.core[i].apic_id == ent->apic_id) {
                        cpu_info.core[i].lint_nmi = ent->lint;
                        break;
                    }
                }
            }
        } else if (cur->type == MADT_TYPE_X2APIC_NMI && cur->length >= sizeof(x2apic_nmi_entry_t)) {
            x2apic_nmi_entry_t *ent = (x2apic_nmi_entry_t *)cur;
            if (ent->x2apic_id == 0xFFFFFFFFU) {
                for (uint32 i = 0; i < cpu_info.nr_possible_cpus; i++) {
                    cpu_info.core[i].lint_nmi = ent->lint;
                }
            } else {
                for (uint32 i = 0; i < cpu_info.nr_possible_cpus; i++) {
                    if (cpu_info.core[i].acpi_proc_id == ent->x2apic_id ||
                        cpu_info.core[i].apic_id == ent->x2apic_id) {
                        cpu_info.core[i].lint_nmi = ent->lint;
                        break;
                    }
                }
            }
        }

        cur = (madt_header_t *)((uint64)cur + cur->length);
    }

    /* 打印处理器厂商、型号与频率信息 */
    PR_INFO("[CPU] Vendor: %s | Model: %s | Base: %d MHz, Max: %d MHz, Bus: %d MHz\n",
            cpu_info.model.manufacturer_name,
            cpu_info.model.model_name,
            cpu_info.model.fundamental_mhz,
            cpu_info.model.maximum_mhz,
            cpu_info.model.bus_mhz);

    /* 打印全局拓扑汇总 */
    PR_OK("[CPU] Topology ready: possible=%d, present=%d, online=%d | MADT rev=%d, guest=%s | BSP APIC=%d, memblock=%ld B\n",
          cpu_info.nr_possible_cpus,
          cpu_info.nr_present_cpus,
          cpu_info.nr_online_cpus,
          madt_rev,
          is_guest ? "YES" : "NO",
          cpu_info.core[0].apic_id,
          alloc_bytes);

    /* 逐核打印逻辑 CPU ID 与物理 APIC ID 映射及硬件属性 */
    for (uint32 i = 0; i < cpu_info.nr_possible_cpus; i++) {
        const cpu_core_t *c = &cpu_info.core[i];
        PR_INFO("  [CPU] Logical ID %d <-> Physical APIC ID %d (ACPI UID=%d, %s, %s, %s, NMI LINT=%d)\n",
                c->logical_id,
                c->apic_id,
                c->acpi_proc_id,
                (i == 0) ? "BSP" : "AP",
                (c->flags & CPU_HW_FLAG_PRESENT) ? "PRESENT" : "HOTPLUG",
                (c->flags & CPU_HW_FLAG_X2APIC) ? "x2APIC" : "LAPIC",
                c->lint_nmi);
    }
}




