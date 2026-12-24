#include "acpi.h"
#include "printk.h"
#include "slub.h"

/* 启动早期由 acpi_init() 固化的 XSDT 物理基址与条目数（彻底脱离 tmp_boot_info 生命周期） */
uint64 g_xsdt_pa    = 0ULL;
uint32 g_xsdt_count = 0U;

/* =========================================================================
 * 1. 基础校验与一级静态表查询服务
 * ========================================================================= */

/**
 * @brief 计算 ACPI 表的 8 位字节校验和（规范要求全表字节和的低 8 位必须为 0）
 *
 * @param table  待校验表的高半区虚拟地址
 * @param length 待校验字节长度
 * @return boolean 校验通过返回 TRUE，异常返回 FALSE
 */
boolean acpi_verify_checksum(const void *table, uint32 length) {
    if (table == NULL || length == 0U) {
        return FALSE;
    }

    const uint8 *bytes = (const uint8 *)table;
    uint8        sum   = 0U;
    for (uint32 i = 0U; i < length; i++) {
        sum += bytes[i];
    }
    return (sum == 0U) ? TRUE : FALSE;
}

/**
 * @brief 按 4 字节签名与序号查找一级 ACPI 静态表（零动态分配，不重复计算校验和）
 *
 * 注：全系统一级表的校验和已在 acpi_init() 阶段一次性校验完毕；
 *     运行期按需查表只做轻量签名与头长检查，避免热循环重复扫表。
 *
 * @param signature ACPI_SIG_* 4 字节表签名
 * @param index     同名表的第 index 个实例（从 0 开始，用于多 SSDT / 多 HPET 等）
 * @return void*    命中返回高半区表指针，未找到或未初始化返回 NULL
 */
void *acpi_get_table(uint32 signature, uint32 index) {
    if (g_xsdt_pa == 0ULL || g_xsdt_count == 0U) {
        return NULL;
    }

    const xsdt_t *xsdt        = (const xsdt_t *)pa_to_va(g_xsdt_pa);
    uint32        match_count = 0U;

    for (uint32 i = 0U; i < g_xsdt_count; i++) {
        uint64 table_phys = xsdt->entries[i];
        if (table_phys == 0ULL) {
            continue;
        }

        acpi_header_t *table = (acpi_header_t *)pa_to_va(table_phys);
        if (table->signature != signature) {
            continue;
        }
        if (table->length < sizeof(acpi_header_t)) {
            continue;
        }

        if (match_count == index) {
            return table;
        }
        match_count++;
    }

    return NULL;
}

/* =========================================================================
 * 2. 表驱动通用子表游标引擎（带 O(1) 一级表指针缓存与 min_elem_size 防护）
 * ========================================================================= */

/**
 * @brief 各类 ACPI 嵌套子表 / 定长数组表的格式元数据描述符
 */
typedef struct {
    uint32 signature;       /* 主表 4 字节签名 */
    uint16 fixed_hdr_size;  /* 主表固定头字节长度（紧跟其后即子表流起点） */
    uint8  type_offset;     /* 子表 type 字段偏移（无 type 填 0） */
    uint8  type_size;       /* type 字段字节宽：0(无type) / 1(u8) / 2(u16) */
    uint8  len_offset;      /* 子表 length 字段偏移 */
    uint8  len_size;        /* length 字段字节宽：0(定长数组) / 1(u8) / 2(u16) / 4(u32) */
    uint16 fixed_stride;    /* 定长数组表的单元素步长（仅 len_size == 0 时生效） */
} acpi_subtable_meta_t;

/* 静态元数据注册表：主表头长与步长直接绑定 sizeof()，杜绝手算偏移出错 */
static const acpi_subtable_meta_t g_acpi_subtable_meta[] = {
    /* signature       fixed_hdr_size           t_off t_sz l_off l_sz fixed_stride */
    { ACPI_SIG_APIC, (uint16)sizeof(madt_t),     0U,  1U,   1U,  1U,  0U },
    { ACPI_SIG_SRAT, (uint16)sizeof(srat_t),     0U,  1U,   1U,  1U,  0U },
    { ACPI_SIG_DMAR, (uint16)sizeof(dmar_t),     0U,  2U,   2U,  2U,  0U },
    { ACPI_SIG_IVRS, (uint16)sizeof(ivrs_t),     0U,  1U,   2U,  2U,  0U },
    { ACPI_SIG_MCFG, (uint16)sizeof(mcfg_t),     0U,  0U,   0U,  0U,  (uint16)sizeof(mcfg_entry_t) },
};

#define ACPI_SUBTABLE_META_COUNT \
    ((uint32)(sizeof(g_acpi_subtable_meta) / sizeof(g_acpi_subtable_meta[0])))

/* 与 g_acpi_subtable_meta 一一对应的一级表只读缓存（消除每次游标推进重扫 XSDT 的开销） */
static const acpi_header_t *g_subtable_root_cache[ACPI_SUBTABLE_META_COUNT];

/**
 * @brief 预热全部已注册子表型主表的虚拟地址缓存（由 acpi_init() 在固化 XSDT 后调用一次）
 */
void acpi_subtable_cache_init(void) {
    for (uint32 i = 0U; i < ACPI_SUBTABLE_META_COUNT; i++) {
        const acpi_header_t *table =
            (const acpi_header_t *)acpi_get_table(g_acpi_subtable_meta[i].signature, 0U);
        if (table != NULL && table->length >= g_acpi_subtable_meta[i].fixed_hdr_size) {
            g_subtable_root_cache[i] = table;
        } else {
            g_subtable_root_cache[i] = NULL;
        }
    }
}

/**
 * @brief 按字节安全读取 1 / 2 / 4 字节小端无符号整数（彻底规避非对齐访存与严格别名 UB）
 */
static inline uint32 acpi_read_le(const uint8 *p, uint8 size) {
    if (size == 1U) {
        return (uint32)p[0];
    }
    if (size == 2U) {
        return (uint32)p[0] | ((uint32)p[1] << 8);
    }
    if (size == 4U) {
        return (uint32)p[0] | ((uint32)p[1] << 8) |
               ((uint32)p[2] << 16) | ((uint32)p[3] << 24);
    }
    return 0U;
}

/**
 * @brief 查找主表签名在 g_acpi_subtable_meta 中的槽位下标（未注册返回 -1）
 */
static inline int32 acpi_find_subtable_meta_idx(uint32 signature) {
    for (uint32 i = 0U; i < ACPI_SUBTABLE_META_COUNT; i++) {
        if (g_acpi_subtable_meta[i].signature == signature) {
            return (int32)i;
        }
    }
    return -1;
}

/**
 * @brief 计算单条子表头部可读的最小合法字节数（防止 0 长度死循环与越界读头）
 */
static inline uint32 acpi_subtable_min_hdr_size(const acpi_subtable_meta_t *m) {
    if (m->len_size == 0U) {
        return m->fixed_stride;
    }
    uint32 t_end = (uint32)m->type_offset + (uint32)m->type_size;
    uint32 l_end = (uint32)m->len_offset  + (uint32)m->len_size;
    return (t_end > l_end) ? t_end : l_end;
}

/**
 * @brief 通用 ACPI 子表游标推进引擎
 *
 * 工程防线：
 *   1. O(1) 直取 g_subtable_root_cache[idx]，避免每次循环重扫 XSDT 与重算 Checksum；
 *   2. 对外部传入的 prev 先校验地址落在 [start, end) 且剩余字节 >= min_hdr，再解引用长度；
 *   3. 逐条校验 entry_len >= min_hdr 且不越过表尾 end；
 *   4. 命中目标类型后自动校验 entry_len >= min_elem_size，拦截损坏固件给出的截断条目，
 *      调用方无需在每个驱动循环内手写重复的 length < sizeof(...) 防御代码。
 *
 * @param signature     主表 4 字节签名
 * @param type          目标子表类型（传 ACPI_SUBTABLE_TYPE_ANY 遍历全部子表）
 * @param min_elem_size 期望结构体的最小安全长度（通常由宏自动传入 sizeof(elem_type)）
 * @param prev          上一次返回的条目指针（首次调用传 NULL）
 * @return const void*  下一个合法且匹配的子表指针，结束或无此表返回 NULL
 */
const void *acpi_subtable_next(uint32 signature, uint32 type,
                               uint32 min_elem_size, const void *prev) {
    int32 meta_idx = acpi_find_subtable_meta_idx(signature);
    if (meta_idx < 0) {
        return NULL;
    }

    const acpi_subtable_meta_t *meta  = &g_acpi_subtable_meta[meta_idx];
    const acpi_header_t        *table = g_subtable_root_cache[meta_idx];
    if (table == NULL) {
        return NULL;
    }

    uint32       min_hdr = acpi_subtable_min_hdr_size(meta);
    const uint8 *start   = (const uint8 *)table + meta->fixed_hdr_size;
    const uint8 *end     = (const uint8 *)table + table->length;
    const uint8 *cursor;

    if (prev == NULL) {
        cursor = start;
    } else {
        const uint8 *p = (const uint8 *)prev;
        if (p < start || p >= end || (uint64)(end - p) < (uint64)min_hdr) {
            return NULL;
        }
        uint32 prev_len = (meta->len_size == 0U)
                              ? meta->fixed_stride
                              : acpi_read_le(p + meta->len_offset, meta->len_size);
        if (prev_len < min_hdr || (uint64)(end - p) < (uint64)prev_len) {
            return NULL;
        }
        cursor = p + prev_len;
    }

    while ((uint64)(end - cursor) >= (uint64)min_hdr) {
        uint32 entry_len = (meta->len_size == 0U)
                               ? meta->fixed_stride
                               : acpi_read_le(cursor + meta->len_offset, meta->len_size);
        if (entry_len < min_hdr || (uint64)(end - cursor) < (uint64)entry_len) {
            PR_WARN("[ACPI] Invalid subtable length (%d), stopping scan.\n", entry_len);
            return NULL;
        }

        boolean matched = (meta->type_size == 0U || type == ACPI_SUBTABLE_TYPE_ANY);
        if (!matched) {
            uint32 entry_type = acpi_read_le(cursor + meta->type_offset, meta->type_size);
            matched = (entry_type == type);
        }

        if (matched) {
            /* 拦截异常固件给出的截断子表，保证调用方强转为 elem_type* 后绝不越界读 */
            if (entry_len < min_elem_size) {
                PR_WARN("[ACPI] Skipping truncated subtable (len=%d < expected=%d).\n",
                        entry_len, min_elem_size);
                cursor += entry_len;
                continue;
            }
            return (const void *)cursor;
        }

        cursor += entry_len;
    }

    return NULL;
}