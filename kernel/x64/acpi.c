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