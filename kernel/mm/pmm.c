#include "pmm.h"
#include "percpu.h"
#include "../init/memblock_init.h"
#include "buddy.h"

/*
 * 全局阶段标志：启动初期为 FALSE（走 memblock），buddy_system_init 末尾置 TRUE（走 Buddy）。
 * 整个运行期恒为 TRUE，配合 __builtin_expect 静态分支预测，热路径零间接跳转与 Retpoline 开销。
 */
static boolean g_pmm_buddy_ready = FALSE;

boolean pmm_is_buddy_ready(void) {
    return g_pmm_buddy_ready;
}

void pmm_mark_buddy_ready(void) {
    __atomic_store_n(&g_pmm_buddy_ready, TRUE, __ATOMIC_RELEASE);
}

uint64 pmm_alloc_node(uint32 order, uint8 target_nid) {
    if (__builtin_expect(g_pmm_buddy_ready, 1)) {
        page_t *page = buddy_alloc_pages_node(order, target_nid);
        return (page != NULL) ? page_to_pa(page) : 0ULL;
    }

    if (order > MAX_ORDER) {
        return 0ULL;
    }
    uint64 size = PAGE_4K_SIZE << order;
    return memblock_alloc_node(size, size, target_nid);
}

void pmm_free(uint64 paddr, uint32 order) {
    if (paddr == 0ULL) {
        return;
    }

    if (__builtin_expect(g_pmm_buddy_ready, 1)) {
        page_t *page = pa_to_page(paddr);
        /* 拦截固件 / 低 1 MB / MMIO 硬件保留页，防止误归还破坏 Buddy */
        if ((page->flags & (1ULL << PG_RESERVED)) != 0ULL) {
            return;
        }
        buddy_free_pages(page);
        return;
    }

    if (order <= MAX_ORDER) {
        memblock_free(paddr, PAGE_4K_SIZE << order);
    }
}