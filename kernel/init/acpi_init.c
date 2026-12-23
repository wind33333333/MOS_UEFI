#include "acpi.h"
#include "printk.h"
#include "slub.h"
#include "uefi_init.h"

extern uint64 g_xsdt_pa;
extern uint32 g_xsdt_count;

/**
* @brief 固化并校验 XSDT 根目录（在 Direct Map 就绪后、任意驱动查表前调用一次）
 */
void acpi_init(void) {
    if (tmp_boot_info == NULL || tmp_boot_info->rsdp == NULL) {
        PR_ERROR("[ACPI] RSDP not provided by bootloader!\n");
        return;
    }

    rsdp_t *rsdp = tmp_boot_info->rsdp;
    if (rsdp->revision < 2U || rsdp->xsdt_address == NULL) {
        PR_ERROR("[ACPI] ACPI 2.0+ XSDT not found (rev=%d)!\n", rsdp->revision);
        return;
    }

    uint64  xsdt_pa = (uint64)rsdp->xsdt_address;
    xsdt_t *xsdt    = (xsdt_t *)pa_to_va(xsdt_pa);

    if (xsdt->acpi_header.length < sizeof(acpi_header_t)) {
        PR_ERROR("[ACPI] Corrupted XSDT length: %d\n", xsdt->acpi_header.length);
        return;
    }
    if (!acpi_verify_checksum(xsdt, xsdt->acpi_header.length)) {
        PR_WARN("[ACPI] XSDT checksum mismatch, continuing anyway.\n");
    }

    g_xsdt_pa    = xsdt_pa;
    g_xsdt_count = (xsdt->acpi_header.length - sizeof(acpi_header_t)) / sizeof(uint64);
}