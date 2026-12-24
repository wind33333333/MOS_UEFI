#include "acpi.h"
#include "printk.h"
#include "slub.h"

/* 启动早期固化 XSDT 物理基址与条目数，彻底脱离 tmp_boot_info 生命周期 */
uint64 g_xsdt_pa    = 0ULL;
uint32 g_xsdt_count = 0U;

/**
 * @brief 计算 ACPI 表的 8 位校验和（规范要求全表字节和的低 8 位必须为 0）
 */
boolean acpi_verify_checksum(const void *table, uint32 length) {
    const uint8 *bytes = (const uint8 *)table;
    uint8 sum = 0U;
    for (uint32 i = 0U; i < length; i++) {
        sum += bytes[i];
    }
    return (sum == 0U) ? TRUE : FALSE;
}

/**
 * @brief 按 4 字节签名与序号按需查找 ACPI 静态表（零动态分配，全生命周期安全）
 *
 * @param signature ACPI_SIG_* 签名宏
 * @param index     同名表的第 index 个实例（从 0 开始，用于多 SSDT / 多 HPET 等场景）
 * @return void*    命中返回高半区表指针，未找到返回 NULL
 */
void *acpi_get_table(uint32 signature, uint32 index) {
    if (g_xsdt_pa == 0ULL || g_xsdt_count == 0U) {
        return NULL;
    }

    xsdt_t *xsdt        = (xsdt_t *)pa_to_va(g_xsdt_pa);
    uint32  match_count = 0U;

    for (uint32 i = 0U; i < g_xsdt_count; i++) {
        uint64 table_phys = (uint64)xsdt->apci_table[i];
        if (table_phys == 0ULL) {
            continue;
        }

        acpi_header_t *table = (acpi_header_t *)pa_to_va(table_phys);
        if (table->signature != signature) {
            continue;
        }
        if (table->length < sizeof(acpi_header_t)) {
            PR_WARN("[ACPI] Skipping corrupted table (len=%d)\n", table->length);
            continue;
        }

        if (match_count == index) {
            if (!acpi_verify_checksum(table, table->length)) {
                PR_WARN("[ACPI] Table checksum mismatch at index %d\n", index);
            }
            return table;
        }
        match_count++;
    }

    return NULL;
}


/**
 * @brief 通用 2 字节 ACPI 子表头（适用于 MADT、SRAT、PPTT 等 {u8 type, u8 length} 格式）
 */
typedef struct {
    uint8 type;
    uint8 length;
} __attribute__((packed)) acpi_subtable_u8_t;

/**
 * @brief 共用内部辅助：游标式遍历 2 字节头变长子表流（MADT / SRAT 共用）
 *
 * 工程防线：
 *   1. 校验主表存在且总长 >= header_size（防止损坏主表下溢）；
 *   2. 对外部传入的 prev 先做范围校验再解引用 length，杜绝非法游标越界读；
 *   3. 逐项校验 length >= 2 且不超出剩余字节，防止 0 长度条目引发死循环或越界。
 *
 * @param signature   主表 4 字节 ACPI 签名（如 ACPI_SIG_APIC / ACPI_SIG_SRAT）
 * @param header_size 主表固定头字节长度（MADT 为 sizeof(madt_t)=44，SRAT 为 sizeof(srat_t)=48）
 * @param type        目标子表类型（传 ACPI_SUBTABLE_TYPE_ANY 遍历全部）
 * @param prev        上一次返回的条目指针（首次传 NULL 从头开始）
 * @return const void* 下一个匹配子表指针，结束或表损坏返回 NULL
 */
const void *acpi_subtable_u8_next(uint32 signature, uint32 header_size,
                                         uint8 type, const void *prev) {
    const acpi_header_t *table = (const acpi_header_t *)acpi_get_table(signature, 0U);
    if (table == NULL || table->length < header_size) {
        return NULL;
    }

    const uint8 *start = (const uint8 *)table + header_size;
    const uint8 *end   = (const uint8 *)table + table->length;
    const uint8 *cursor;

    if (prev == NULL) {
        cursor = start;
    } else {
        const uint8 *p = (const uint8 *)prev;
        /* 先校验指针落在有效区间且至少可读出 2 字节子表头，再解引用 prev_hdr->length */
        if (p < start || p >= end ||
            (uint64)(end - p) < sizeof(acpi_subtable_u8_t)) {
            return NULL;
        }
        const acpi_subtable_u8_t *prev_hdr = (const acpi_subtable_u8_t *)p;
        if (prev_hdr->length < sizeof(acpi_subtable_u8_t) ||
            (uint64)(end - p) < (uint64)prev_hdr->length) {
            return NULL;
        }
        cursor = p + prev_hdr->length;
    }

    while ((uint64)(end - cursor) >= sizeof(acpi_subtable_u8_t)) {
        const acpi_subtable_u8_t *entry = (const acpi_subtable_u8_t *)cursor;
        if (entry->length < sizeof(acpi_subtable_u8_t) ||
            (uint64)(end - cursor) < (uint64)entry->length) {
            PR_WARN("[ACPI] Invalid subtable entry (type=%d, len=%d), stopping scan.\n",
                    (uint32)entry->type, (uint32)entry->length);
            return NULL;
        }

        if (type == ACPI_SUBTABLE_TYPE_ANY || entry->type == type) {
            return (const void *)entry;
        }
        cursor += entry->length;
    }

    return NULL;
}

