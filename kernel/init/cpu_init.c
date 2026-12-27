#include "../x64/acpi.h"
#include "memblock_init.h"
#include "moslib.h"
#include "../x64/msr.h"
#include "printk.h"
#include "../x64/cpu.h"

/* =========================================================================
 * 1. CPU 型号与标称主频采集（Intel CPUID 0x16 / AMD Zen P-State 0 MSR）
 * ========================================================================= */

/**
 * @brief 精确判定 12 字节 CPUID 厂商字符串是否为 "AuthenticAMD"（零外部库依赖）
 */
static inline boolean cpu_is_vendor_amd(const char8 vendor[13]) {
    static const char8 amd_sig[12] = {
        'A', 'u', 't', 'h', 'e', 'n', 't', 'i', 'c', 'A', 'M', 'D'
    };
    for (uint32 i = 0U; i < 12U; i++) {
        if (vendor[i] != amd_sig[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

/**
 * @brief 读取 AMD Zen 系列处理器的 P-State 0 基础主频（单位：MHz）
 *
 * 说明：AMD 处理器通常不实现 Intel 的 CPUID Leaf 0x16，需在物理真机环境下
 * 通过读取 MSR 0xC0010064 (PStateDef0) 解码基础频率；虚拟化 Guest 环境下直接跳过。
 *
 * @return uint32 基础主频（MHz），虚拟机或不支持的家族返回 0
 */
static inline uint32 amd_get_pstate0_mhz(void) {
    /* 复用全局虚拟化检测，Guest 环境下跳过物理电源 MSR 读取以防触发 #GP */
    if (cpu_in_hypervisor()) {
        return 0U;
    }

    uint32 eax = 0U, ebx = 0U, ecx = 0U, edx = 0U;
    asm_cpuid(0x01U, &eax, &ebx, &ecx, &edx);

    uint32 base_family = (eax >> 8)  & 0x0FU;
    uint32 ext_family  = (eax >> 20) & 0xFFU;
    uint32 family      = (base_family == 0x0FU) ? (base_family + ext_family) : base_family;

    if (family == 0x17U || family == 0x19U) {
        /* Zen 1 ~ Zen 4：CoreFreq = (FID * 200) / DfsId (MHz) */
        uint64 msr_val = asm_rdmsr(AMD_PSTATE_DEF_0_MSR);
        if ((msr_val & (1ULL << 63)) != 0ULL) {
            uint32 fid    = (uint32)(msr_val & 0xFFU);
            uint32 dfs_id = (uint32)((msr_val >> 8) & 0x3FU);
            if (fid != 0U && dfs_id != 0U) {
                return (fid * 200U) / dfs_id;
            }
        }
    } else if (family == 0x1AU) {
        /* Zen 5：CoreFreq = FID[11:0] * 5 (MHz) */
        uint64 msr_val = asm_rdmsr(AMD_PSTATE_DEF_0_MSR);
        if ((msr_val & (1ULL << 63)) != 0ULL) {
            return (uint32)(msr_val & 0xFFFU) * 5U;
        }
    }
    return 0U;
}

/**
 * @brief 通过 CPUID 采集处理器厂商名、型号品牌字符串与标称频率
 */
static inline void get_cpu_model_info(void) {
    uint32       max_basic_leaf = 0U, max_ext_leaf = 0U;
    uint32       ebx = 0U, ecx = 0U, edx = 0U;
    cpu_model_t *cpu_model = &cpu_info.model;

    /* 1. 获取厂商名称字符串（EBX + EDX + ECX 共 12 字节）与基础最大 Leaf */
    asm_cpuid(0U, &max_basic_leaf,
              (uint32 *)&cpu_model->manufacturer_name[0],
              (uint32 *)&cpu_model->manufacturer_name[8],
              (uint32 *)&cpu_model->manufacturer_name[4]);
    cpu_model->manufacturer_name[12] = '\0';

    /* 2. 获取 48 字节处理器型号品牌字符串（Extended Leaf 0x80000002 .. 0x80000004） */
    asm_cpuid(0x80000000U, &max_ext_leaf, &ebx, &ecx, &edx);
    if (max_ext_leaf >= 0x80000004U) {
        asm_cpuid(0x80000002U,
                  (uint32 *)&cpu_model->model_name[0],  (uint32 *)&cpu_model->model_name[4],
                  (uint32 *)&cpu_model->model_name[8],  (uint32 *)&cpu_model->model_name[12]);
        asm_cpuid(0x80000003U,
                  (uint32 *)&cpu_model->model_name[16], (uint32 *)&cpu_model->model_name[20],
                  (uint32 *)&cpu_model->model_name[24], (uint32 *)&cpu_model->model_name[28]);
        asm_cpuid(0x80000004U,
                  (uint32 *)&cpu_model->model_name[32], (uint32 *)&cpu_model->model_name[36],
                  (uint32 *)&cpu_model->model_name[40], (uint32 *)&cpu_model->model_name[44]);
        cpu_model->model_name[48] = '\0';
    } else {
        cpu_model->model_name[0] = '\0';
    }

    /* 3. 获取标称频率（Intel 走 Leaf 0x16；AuthenticAMD 降级读取 P-State 0 MSR） */
    if (max_basic_leaf >= 0x16U) {
        asm_cpuid(0x16U, &cpu_model->fundamental_mhz,
                  &cpu_model->maximum_mhz, &cpu_model->bus_mhz, &edx);
    } else {
        cpu_model->fundamental_mhz = 0U;
        cpu_model->maximum_mhz     = 0U;
        cpu_model->bus_mhz         = 0U;
    }

    if (cpu_model->fundamental_mhz == 0U && cpu_is_vendor_amd(cpu_model->manufacturer_name)) {
        cpu_model->fundamental_mhz = amd_get_pstate0_mhz();
        cpu_model->maximum_mhz     = cpu_model->fundamental_mhz;
        cpu_model->bus_mhz         = (cpu_model->fundamental_mhz != 0U) ? 100U : 0U;
    }
}

/* =========================================================================
 * 2. MADT 处理器条目过滤、提取与去重辅助
 * ========================================================================= */

/**
 * @brief 判定单条 MADT 处理器条目是否应计入 nr_possible_cpus
 *
 * 规则：
 *   1. ACPI 6.3+ 标准：Enabled (Bit 0) 或 Online Capable (Bit 1) 置位 -> 有效；
 *   2. 虚拟化旧版兼容：Guest 环境且 MADT rev < 5（早于 ACPI 6.3）时，未插入热插拔槽位
 *      的 flags 恒为 0，放行视作可热插拔预留槽位；
 *   3. 物理真机上 flags == 0 一律视为 BIOS 屏蔽核或空插槽，严格丢弃。
 */
static inline boolean madt_cpu_is_possible(uint32 flags, uint8 madt_rev, boolean is_guest) {
    if (MADT_LAPIC_IS_USABLE(flags)) {
        return TRUE;
    }
    if (is_guest && madt_rev < 5U) {
        return TRUE;
    }
    return FALSE;
}

/**
 * @brief 统一解析单条 MADT 处理器条目（兼容 Type 0 LAPIC 与 Type 9 x2APIC）
 *
 * 前半段按条目类型提取裸字段并拦截广播/非法占位 ID（0xFF / 0xFFFFFFFF），
 * 后半段共用一套可用性校验与内部 hw_flags 组装逻辑，消除重复代码。
 */
static boolean madt_extract_cpu_entry(const madt_header_t *hdr,
                                      uint8   madt_rev,
                                      boolean is_guest,
                                      uint32 *out_apic_id,
                                      uint32 *out_acpi_uid,
                                      uint8  *out_hw_flags) {
    uint32 apic_id   = 0U;
    uint32 acpi_uid  = 0U;
    uint32 raw_flags = 0U;
    uint8  hw_flags  = 0U;

    if (hdr->type == MADT_TYPE_X2APIC) {
        if (hdr->length < sizeof(x2apic_entry_t)) {
            return FALSE;
        }
        const x2apic_entry_t *ent = (const x2apic_entry_t *)hdr;
        if (ent->x2apic_id == 0xFFFFFFFFU) {
            return FALSE;
        }
        apic_id   = ent->x2apic_id;
        acpi_uid  = ent->processor_id;
        raw_flags = ent->flags;
        hw_flags  = CPU_HW_FLAG_X2APIC;
    } else if (hdr->type == MADT_TYPE_LAPIC) {
        if (hdr->length < sizeof(apic_entry_t)) {
            return FALSE;
        }
        const apic_entry_t *ent = (const apic_entry_t *)hdr;
        if (ent->apic_id == 0xFFU) {
            return FALSE;
        }
        apic_id   = (uint32)ent->apic_id;
        acpi_uid  = (uint32)ent->processor_id;
        raw_flags = ent->flags;
        hw_flags  = 0U;
    } else {
        return FALSE;
    }

    if (!madt_cpu_is_possible(raw_flags, madt_rev, is_guest)) {
        return FALSE;
    }

    if ((raw_flags & MADT_LAPIC_FLAG_ENABLED) != 0U) {
        hw_flags |= CPU_HW_FLAG_PRESENT;
    }
    /* 显式置位 Bit 1，或经由 Guest 旧版 MADT 放行的离线槽位，统一标为可热插拔 */
    if ((raw_flags & MADT_LAPIC_FLAG_ONLINE_CAPABLE) != 0U ||
        (raw_flags & MADT_LAPIC_FLAG_ENABLED) == 0U) {
        hw_flags |= CPU_HW_FLAG_ONLINE_CAPABLE;
    }

    *out_apic_id  = apic_id;
    *out_acpi_uid = acpi_uid;
    *out_hw_flags = hw_flags;
    return TRUE;
}

/**
 * @brief Pass 1 无额外内存去重：检查 target_uid 在 stop_entry 之前是否已经出现过
 */
static boolean madt_uid_seen_before(const madt_header_t *stop_entry,
                                    uint8 madt_rev, boolean is_guest, uint32 target_uid) {
    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, ACPI_SUBTABLE_TYPE_ANY, madt_header_t, scan) {
        if (scan == stop_entry) {
            break;
        }
        uint32 hw_apic_id = 0U, acpi_uid = 0U;
        uint8  hw_flags   = 0U;
        if (madt_extract_cpu_entry(scan, madt_rev, is_guest, &hw_apic_id, &acpi_uid, &hw_flags)) {
            if (acpi_uid == target_uid) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

/**
 * @brief 将 MADT NMI 条目的 LINT 引脚号绑定到目标（或全体）逻辑处理器
 *
 * 两阶段严格匹配策略：
 *   1. 若命中广播通配值（Type 4 为 0xFF，Type 10 为 0xFFFFFFFF），直接写入全体核；
 *   2. 第一阶段按 ACPI 规范精确匹配 acpi_proc_id（UID）；
 *   3. 仅当全表均未命中 UID 时，第二阶段才回退匹配物理 apic_id（兼容不规范 BIOS），
 *      彻底杜绝稀疏 APIC ID 拓扑下回退条件抢先误伤其他核心。
 *
 * @param target_uid    MADT NMI 条目给出的目标处理器标识
 * @param broadcast_val 广播通配值（Type 4 = 0xFFU，Type 10 = 0xFFFFFFFFU）
 * @param lint          Local APIC LINT 引脚号（0 = LINT0，1 = LINT1）
 */
static void cpu_apply_nmi_lint(uint32 target_uid, uint32 broadcast_val, uint8 lint) {
    if (target_uid == broadcast_val) {
        for (uint32 i = 0U; i < cpu_info.nr_possible_cpus; i++) {
            cpu_info.core[i].lint_nmi = lint;
        }
        return;
    }

    /* 阶段 1：严格按 ACPI Processor UID 精确匹配 */
    for (uint32 i = 0U; i < cpu_info.nr_possible_cpus; i++) {
        if (cpu_info.core[i].acpi_proc_id == target_uid) {
            cpu_info.core[i].lint_nmi = lint;
            return;
        }
    }

    /* 阶段 2：全表无 UID 命中时，回退按物理 APIC ID 匹配以兼容异常固件 */
    for (uint32 i = 0U; i < cpu_info.nr_possible_cpus; i++) {
        if (cpu_info.core[i].apic_id == target_uid) {
            cpu_info.core[i].lint_nmi = lint;
            return;
        }
    }
}

/* =========================================================================
 * 3. 动态拓扑表分配（逐表 memblock_zalloc + 热点可写位图 64 B 缓存行隔离）
 * ========================================================================= */

/**
 * @brief 按精确可能核数逐表分配 5 个 CPU 拓扑与位图数组
 *
 * 对齐策略：
 *   - core[] / logicid_to_apicid[] / possible_mask[] / present_mask[]：8 B 自然对齐；
 *   - online_mask[]：独占 64 B 缓存行对齐，防止 AP 并发上线写位图时与相邻只读表伪共享。
 *
 * @param nr_possible Pass 1 统计出的精确最大可能逻辑核数
 * @return uint64     5 张表累计分配的总字节数
 */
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
        PR_ERROR("PANIC: [CPU] memblock_zalloc failed for topology tables (nr_possible=%d)!\n",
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

    return sz_hw + sz_lid2aid + (mask_bytes * 3ULL);
}

/* =========================================================================
 * 4. 核心入口：解析 ACPI MADT 并建立完整多核拓扑
 * ========================================================================= */

/**
 * @brief 解析 ACPI MADT，动态分配拓扑表、统计三项核数并建立完整 CPU 拓扑
 *
 * 流程：
 *   Pass 1 -> 基于 ACPI_FOR_EACH_SUBTABLE 去重扫描，统计无上限精确可能核数 cap_possible；
 *   Alloc  -> 通过 memblock_zalloc 逐表动态分配 5 个拓扑与位图数组；
 *   Pass 2 -> 线性填充 core[]、合并 Type 0 / Type 9 标志位（优先采用 32 位 x2APIC ID），
 *             将当前运行的 BSP 交换固定至 logical_id == 0，同步写入三张动态 cpumask；
 *   Pass 3 -> 先挂载 Type 4 (LAPIC NMI)，再挂载 Type 10 (x2APIC NMI，确定性优先覆盖)。
 */
void parse_cpu_info(void) {
    get_cpu_model_info();

    const madt_t *madt = (const madt_t *)acpi_get_table(ACPI_SIG_APIC, 0U);
    if (madt == NULL || madt->acpi_header.length < sizeof(madt_t)) {
        PR_ERROR("[CPU] No valid ACPI MADT table found!\n");
        while (1) asm_hlt();
    }

    uint8   madt_rev    = madt->acpi_header.revision;
    boolean is_guest    = cpu_in_hypervisor();
    uint32  bsp_apic_id = (uint32)asm_rdmsr(APIC_ID_MSR);

    /* ---------------------------------------------------------------------
     * Pass 1：扫描 MADT 去重统计最大可能核数（无编译期硬上限截断）
     * --------------------------------------------------------------------- */
    uint32 cap_possible = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, ACPI_SUBTABLE_TYPE_ANY, madt_header_t, cur) {
        uint32 hw_apic_id = 0U, acpi_uid = 0U;
        uint8  hw_flags   = 0U;
        if (madt_extract_cpu_entry(cur, madt_rev, is_guest, &hw_apic_id, &acpi_uid, &hw_flags)) {
            if (!madt_uid_seen_before(cur, madt_rev, is_guest, acpi_uid)) {
                cap_possible++;
            }
        }
    }

    if (cap_possible == 0U) {
        PR_ERROR("[CPU] No usable CPU entry found in MADT (rev=%d, guest=%d)!\n",
                 (uint32)madt_rev, (uint32)is_guest);
        while (1) asm_hlt();
    }

    /* 按实测核数动态分配 5 个拓扑与掩码数组 */
    uint64 alloc_bytes = cpu_info_alloc_tables(cap_possible);

    /* ---------------------------------------------------------------------
     * Pass 2：线性紧凑填充并合并 Type 0 / Type 9，精确统计 possible / present
     * --------------------------------------------------------------------- */
    uint32 filled      = 0U;
    uint32 present_cnt = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, ACPI_SUBTABLE_TYPE_ANY, madt_header_t, cur) {
        uint32 hw_apic_id = 0U, acpi_uid = 0U;
        uint8  hw_flags   = 0U;
        if (!madt_extract_cpu_entry(cur, madt_rev, is_guest, &hw_apic_id, &acpi_uid, &hw_flags)) {
            continue;
        }

        boolean duplicate = FALSE;
        for (uint32 i = 0U; i < filled; i++) {
            if (cpu_info.core[i].acpi_proc_id == acpi_uid) {
                duplicate = TRUE;
                uint8 old_flags = cpu_info.core[i].flags;

                /* 同一 UID 同时存在 Type 0 与 Type 9 时，强制采用 Type 9 的 32 位 x2APIC ID */
                if ((hw_flags & CPU_HW_FLAG_X2APIC) != 0U) {
                    cpu_info.core[i].apic_id = hw_apic_id;
                }
                cpu_info.core[i].flags |= hw_flags;

                /* 仅在首次置位 PRESENT 时累加，防止 Type 0 / Type 9 合并重复计数 */
                if ((old_flags & CPU_HW_FLAG_PRESENT) == 0U &&
                    (hw_flags  & CPU_HW_FLAG_PRESENT) != 0U) {
                    present_cnt++;
                }
                break;
            }
        }

        if (!duplicate && filled < cap_possible) {
            cpu_info.core[filled].apic_id      = hw_apic_id;
            cpu_info.core[filled].acpi_proc_id = acpi_uid;
            cpu_info.core[filled].lint_nmi     = 0xFFU; /* 默认未配置 NMI */
            cpu_info.core[filled].flags        = hw_flags;
            if ((hw_flags & CPU_HW_FLAG_PRESENT) != 0U) {
                present_cnt++;
            }
            filled++;
        }
    }

    /* 强制将当前正在执行初始化的 BSP 交换至 logical_id == 0 */
    boolean bsp_found = FALSE;
    for (uint32 i = 0U; i < filled; i++) {
        if (cpu_info.core[i].apic_id == bsp_apic_id) {
            if (i != 0U) {
                cpu_core_t tmp   = cpu_info.core[0];
                cpu_info.core[0] = cpu_info.core[i];
                cpu_info.core[i] = tmp;
            }
            bsp_found = TRUE;
            break;
        }
    }
    if (!bsp_found) {
        PR_WARN("[CPU] BSP APIC ID %d not matched in MADT, keeping slot 0 as BSP.\n",
                bsp_apic_id);
    }

    /* 兜底校验：正在运行的 BSP 必然处于 present 状态 */
    if ((cpu_info.core[0].flags & CPU_HW_FLAG_PRESENT) == 0U) {
        cpu_info.core[0].flags |= CPU_HW_FLAG_PRESENT;
        present_cnt++;
    }

    /* 锁定三项核数（启动阶段仅 BSP 在线，AP 唤醒后由 cpu_mark_online 递增） */
    cpu_info.nr_possible_cpus = filled;
    cpu_info.nr_present_cpus  = present_cnt;
    cpu_info.nr_online_cpus   = 1U;

    /* 编排连续 logical_id，同步写入查表数组与三张动态 cpumask */
    for (uint32 i = 0U; i < cpu_info.nr_possible_cpus; i++) {
        cpu_info.core[i].logical_id   = i;
        cpu_info.logicid_to_apicid[i] = cpu_info.core[i].apic_id;

        cpumask_set_cpu(cpu_info.possible_mask, i);
        if ((cpu_info.core[i].flags & CPU_HW_FLAG_PRESENT) != 0U) {
            cpumask_set_cpu(cpu_info.present_mask, i);
        }
    }
    cpumask_set_cpu(cpu_info.online_mask, 0U);

    /* ---------------------------------------------------------------------
     * Pass 3：精确分流绑定 NMI LINT（x2APIC NMI 后执行，确定性优先覆盖 LAPIC NMI）
     * 注：ACPI_FOR_EACH_SUBTABLE 已自动传入 sizeof(elem_type) 拦截截断条目
     * --------------------------------------------------------------------- */
    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_LAPIC_NMI, apic_nmi_entry_t, ent) {
        cpu_apply_nmi_lint((uint32)ent->apic_id, 0xFFU, ent->lint);
    }
    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_X2APIC_NMI, x2apic_nmi_entry_t, ent) {
        cpu_apply_nmi_lint(ent->x2apic_id, 0xFFFFFFFFU, ent->lint);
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
          (uint32)madt_rev,
          is_guest ? "YES" : "NO",
          cpu_info.core[0].apic_id,
          alloc_bytes);

    /* 逐核打印逻辑 CPU ID 与物理 APIC ID 映射及硬件属性 */
    for (uint32 i = 0U; i < cpu_info.nr_possible_cpus; i++) {
        const cpu_core_t *c = &cpu_info.core[i];
        PR_INFO("[CPU] Logical ID %d <-> Physical APIC ID %d (ACPI UID=%d, %s, %s, %s, NMI LINT=%d)\n",
                c->logical_id,
                c->apic_id,
                c->acpi_proc_id,
                (i == 0U) ? "BSP" : "AP",
                ((c->flags & CPU_HW_FLAG_PRESENT) != 0U) ? "PRESENT" : "HOTPLUG",
                ((c->flags & CPU_HW_FLAG_X2APIC)  != 0U) ? "x2APIC"  : "LAPIC",
                (uint32)c->lint_nmi);
    }
}