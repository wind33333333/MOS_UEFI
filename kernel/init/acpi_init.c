#include "../x64/acpi.h"
#include "printk.h"
#include "slub.h"
#include "uefi_init.h"

extern uint64 g_xsdt_pa;
extern uint32 g_xsdt_count;

/**
 * @brief 校验 RSDP 的 8 字节魔法签名 "RSD PTR "（零外部库依赖）
 */
static boolean acpi_check_rsdp_signature(const char8 sig[8]) {
    static const char8 expected[8] = { 'R', 'S', 'D', ' ', 'P', 'T', 'R', ' ' };
    for (uint32 i = 0U; i < 8U; i++) {
        if (sig[i] != expected[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

/**
 * @brief 将 32 位小端 ACPI 表签名解码为可读的 4 字符 NUL 结尾字符串（供日志打印）
 */
static inline void acpi_sig_to_str(uint32 signature, char8 out[5]) {
    out[0] = (char8)((signature >> 0)  & 0xFFU);
    out[1] = (char8)((signature >> 8)  & 0xFFU);
    out[2] = (char8)((signature >> 16) & 0xFFU);
    out[3] = (char8)((signature >> 24) & 0xFFU);
    out[4] = '\0';
}

/**
 * @brief 启动早期固化 XSDT、前置完成全表校验和检查并预热子表根指针缓存
 *
 * 调用时机：高半区 Direct Map 就绪后、任何依赖 ACPI 的子系统（CPU / NUMA / IOAPIC / HPET）之前。
 * 核心职责：
 *   1. 校验 RSDP 签名、v1/v2 校验和与 XSDT 签名/长度/校验和；
 *   2. 将 XSDT 物理地址与条目数固化到静态变量，彻底脱离 tmp_boot_info 生命周期；
 *   3. 一次性遍历并校验 XSDT 中的全部一级静态表并输出启动清单日志，后续运行期查表零重复校验；
 *   4. 预热 g_subtable_root_cache[]，使 ACPI_FOR_EACH_SUBTABLE 达到 O(1) 定位主表。
 */
void acpi_init(void) {
    if (tmp_boot_info == NULL || tmp_boot_info->rsdp == NULL) {
        PR_ERROR("[ACPI] RSDP not provided by bootloader!\n");
        return;
    }

    const rsdp_t *rsdp = tmp_boot_info->rsdp;

    /* 1. 校验 RSDP 魔法签名与版本号（仅支持 UEFI 标准的 ACPI 2.0+ XSDT） */
    if (!acpi_check_rsdp_signature(rsdp->signature)) {
        PR_ERROR("[ACPI] Invalid RSDP signature!\n");
        return;
    }
    if (!acpi_verify_checksum(rsdp, 20U)) {
        PR_WARN("[ACPI] RSDP v1 (20 B) checksum mismatch.\n");
    }
    if (rsdp->revision < 2U || rsdp->xsdt_address == 0ULL) {
        PR_ERROR("[ACPI] ACPI 2.0+ XSDT not found (rev=%d, xsdt_pa=%#lx)!\n",
                 (uint32)rsdp->revision, rsdp->xsdt_address);
        return;
    }
    if (rsdp->length >= sizeof(rsdp_t) && !acpi_verify_checksum(rsdp, rsdp->length)) {
        PR_WARN("[ACPI] RSDP v2 extended checksum mismatch (len=%d).\n", rsdp->length);
    }

    /* 2. 映射并校验 XSDT 总目录头 */
    uint64        xsdt_pa = rsdp->xsdt_address;
    const xsdt_t *xsdt    = (const xsdt_t *)pa_to_va(xsdt_pa);

    if (xsdt->acpi_header.signature != ACPI_SIG_XSDT) {
        PR_ERROR("[ACPI] Invalid XSDT signature (%#lx) at pa=%#lx!\n",
                 (uint64)xsdt->acpi_header.signature, xsdt_pa);
        return;
    }
    if (xsdt->acpi_header.length < sizeof(acpi_header_t)) {
        PR_ERROR("[ACPI] Corrupted XSDT length: %d\n", xsdt->acpi_header.length);
        return;
    }
    if (!acpi_verify_checksum(xsdt, xsdt->acpi_header.length)) {
        PR_WARN("[ACPI] XSDT checksum mismatch, continuing anyway.\n");
    }

    g_xsdt_pa    = xsdt_pa;
    g_xsdt_count = (xsdt->acpi_header.length - (uint32)sizeof(acpi_header_t)) / (uint32)sizeof(uint64);

    /* 3. 前置一次性校验全部一级 ACPI 静态表并打印清单（运行期不再重复算校验和） */
    PR_INFO("[ACPI] XSDT ready at pa=%#lx (entries=%d):\n", g_xsdt_pa, g_xsdt_count);

    for (uint32 i = 0U; i < g_xsdt_count; i++) {
        uint64 table_phys = xsdt->entries[i];
        if (table_phys == 0ULL) {
            continue;
        }

        const acpi_header_t *table = (const acpi_header_t *)pa_to_va(table_phys);
        char8 sig_str[5];
        acpi_sig_to_str(table->signature, sig_str);

        if (table->length < sizeof(acpi_header_t)) {
            PR_WARN("  [ACPI] Table %s at pa=%#lx has corrupted length (%d B), skipping.\n",
                    sig_str, table_phys, table->length);
            continue;
        }

        boolean csum_ok = acpi_verify_checksum(table, table->length);
        if (!csum_ok) {
            PR_WARN("  [ACPI] Table %s | pa=%#lx | len=%d B | rev=%d | checksum=BAD\n",
                    sig_str, table_phys, table->length, (uint32)table->revision);
        } else {
            PR_INFO("  [ACPI] Table %s | pa=%#lx | len=%d B | rev=%d | checksum=OK\n",
                    sig_str, table_phys, table->length, (uint32)table->revision);
        }
    }

    /* 4. 预热 MADT / SRAT / DMAR / IVRS / MCFG 一级表指针缓存 */
    acpi_subtable_cache_init();
}