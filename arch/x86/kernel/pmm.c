#include <autoconf.h>
#ifdef CONFIG_VM
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <kernel/string.h>
#include <kernel/spinlock.h>

#define LOW_RESERVE 0x100000ULL
#define MAX_MEM (1024ULL * 1024 * 1024)
#define NF (MAX_MEM / 4096)
#define MAX_ORDER PMM_MAX_ORDER

static uint8_t bmp[NF / 8];
static uint32_t refs[NF];
static int32_t free_head[MAX_ORDER + 1];
static int32_t free_next[NF];
static int32_t free_prev[NF];
static int8_t free_order[NF];
static uint64_t managed_pages;
static uint64_t free_pages;
static int buddy_ready;
static int oom_reported;
DEFINE_SPINLOCK(pmm_lock);

static int page_free(size_t i) {
    return !(bmp[i >> 3] & (1u << (i & 7)));
}

static void page_mark_free(size_t i) {
    bmp[i >> 3] &= ~(1u << (i & 7));
}

static void page_mark_used(size_t i) {
    bmp[i >> 3] |= (1u << (i & 7));
}

static void free_add_locked(unsigned int order, size_t pfn) {
    free_next[pfn] = free_head[order];
    free_prev[pfn] = -1;
    if (free_head[order] >= 0)
        free_prev[free_head[order]] = (int32_t)pfn;
    free_head[order] = (int32_t)pfn;
    free_order[pfn] = (int8_t)order;
}

static void free_remove_locked(unsigned int order, size_t pfn) {
    int32_t prev = free_prev[pfn];
    int32_t next = free_next[pfn];
    if (prev >= 0)
        free_next[prev] = next;
    else
        free_head[order] = next;
    if (next >= 0)
        free_prev[next] = prev;
    free_next[pfn] = -1;
    free_prev[pfn] = -1;
    free_order[pfn] = -1;
}

static void buddy_build_locked(void) {
    if (buddy_ready)
        return;
    for (unsigned int order = 0; order <= MAX_ORDER; order++)
        free_head[order] = -1;
    memset(free_next, 0xFF, sizeof(free_next));
    memset(free_prev, 0xFF, sizeof(free_prev));
    memset(free_order, 0xFF, sizeof(free_order));
    uint64_t fp = 0;
    for (size_t i = 0; i < NF; i++) {
        if (page_free(i)) {
            free_add_locked(0, i);
            fp++;
        }
    }
    for (unsigned int order = 1; order <= MAX_ORDER; order++) {
        size_t blocks = NF >> order;
        size_t child = 1ULL << (order - 1);
        for (size_t idx = 0; idx < blocks; idx++) {
            size_t left = idx << order;
            size_t right = left + child;
            if ((int)free_order[left] == (int)order - 1 &&
                (int)free_order[right] == (int)order - 1) {
                free_remove_locked(order - 1, left);
                free_remove_locked(order - 1, right);
                free_add_locked(order, left);
            }
        }
    }
    free_pages = fp;
    buddy_ready = 1;
}

static int buddy_take_pfn_locked(size_t pfn) {
    for (int order = MAX_ORDER; order >= 0; order--) {
        size_t block = pfn & ~(((size_t)1 << order) - 1);
        if ((int)free_order[block] != order)
            continue;
        free_remove_locked((unsigned int)order, block);
        size_t cur = block;
        for (int o = order - 1; o >= 0; o--) {
            size_t half = (size_t)1 << o;
            if (pfn < cur + half) {
                free_add_locked((unsigned int)o, cur + half);
            } else {
                free_add_locked((unsigned int)o, cur);
                cur += half;
            }
        }
        return 1;
    }
    return 0;
}

static void buddy_insert_locked(size_t pfn, unsigned int order) {
    size_t cur = pfn;
    unsigned int o = order;
    while (o < MAX_ORDER) {
        size_t buddy = cur ^ ((size_t)1 << o);
        if (buddy >= NF || (int)free_order[buddy] != (int)o)
            break;
        free_remove_locked(o, buddy);
        if (buddy < cur)
            cur = buddy;
        o++;
    }
    free_add_locked(o, cur);
}

static void free_block_locked(size_t pfn, unsigned int order) {
    size_t pages = 1ULL << order;
    for (size_t k = 0; k < pages; k++) {
        size_t p = pfn + k;
        page_mark_free(p);
        refs[p] = 0;
    }
    free_pages += pages;
    buddy_insert_locked(pfn, order);
    oom_reported = 0;
}

void pmm_init(void) {
    memset(bmp, 0xFF, sizeof(bmp));
    memset(refs, 0, sizeof(refs));
    managed_pages = 0;
    free_pages = 0;
    buddy_ready = 0;
    oom_reported = 0;
    spinlock_init(&pmm_lock);
    con_puts("[PMM] Initialized.\n");
}

void pmm_add_region(uint64_t base, uint64_t len) {
    if (!len)
        return;
    uint64_t end = base + len;
    if (end < base)
        end = ~0ULL;
    uint64_t start = base < LOW_RESERVE ? LOW_RESERVE : base;
    start = (start + 4095) & ~4095ULL;
    if (end > MAX_MEM)
        end = MAX_MEM;
    if (start >= end)
        return;
    uint64_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    for (uint64_t a = start; a < end; a += 4096) {
        size_t i = a / 4096;
        if (i < NF && !page_free(i)) {
            page_mark_free(i);
            managed_pages++;
            free_pages++;
            if (buddy_ready)
                buddy_insert_locked(i, 0);
        }
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
}

void pmm_reserve_region(uint64_t base, uint64_t len) {
    if (!len)
        return;
    uint64_t end = base + len;
    if (end < base)
        end = ~0ULL;
    uint64_t start = base < LOW_RESERVE ? LOW_RESERVE : base;
    start = start & ~4095ULL;
    if (end > MAX_MEM)
        end = MAX_MEM;
    if (start >= end)
        return;
    uint64_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    for (uint64_t a = start; a < end; a += 4096) {
        size_t i = a / 4096;
        if (i < NF && page_free(i)) {
            if (buddy_ready && !buddy_take_pfn_locked(i))
                continue;
            page_mark_used(i);
            managed_pages--;
            free_pages--;
        }
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
}

void pmm_reserve(uint64_t lo, uint64_t hi) {
    if (hi > lo)
        pmm_reserve_region(lo, hi - lo);
}

uint64_t pmm_alloc_order(unsigned int order) {
    if (order > MAX_ORDER)
        return 0;
    size_t pages = 1ULL << order;
    uint64_t flags;
    uint64_t a = 0;
    spin_lock_irqsave(&pmm_lock, &flags);
    if (!buddy_ready)
        buddy_build_locked();
    int found = -1;
    for (unsigned int o = order; o <= MAX_ORDER; o++) {
        if (free_head[o] >= 0) {
            found = (int)o;
            break;
        }
    }
    if (found >= 0) {
        size_t start = (size_t)free_head[found];
        free_remove_locked((unsigned int)found, start);
        while ((unsigned int)found > order) {
            found--;
            size_t half = 1ULL << found;
            free_add_locked((unsigned int)found, start + half);
        }
        for (size_t k = 0; k < pages; k++) {
            size_t p = start + k;
            page_mark_used(p);
            refs[p] = 1;
        }
        free_pages -= pages;
        a = (uint64_t)start * 4096;
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    if (!a) {
        if (!oom_reported) {
            oom_reported = 1;
            con_puts("[PMM] Out of physical memory!\n");
        }
        return 0;
    }
    memset(phys_to_virt(a), 0, pages * 4096);
    return a;
}

uint64_t pmm_alloc(void) {
    return pmm_alloc_order(0);
}

void pmm_ref(uint64_t a) {
    if (a < LOW_RESERVE) return;
    size_t i = a / 4096;
    uint64_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    if (i < NF && refs[i] && refs[i] < 0xFFFFFFFFu) refs[i]++;
    spin_unlock_irqrestore(&pmm_lock, flags);
}

int pmm_refcount(uint64_t a) {
    if (a < LOW_RESERVE) return 0;
    size_t i = a / 4096;
    uint64_t flags;
    int r = 0;
    spin_lock_irqsave(&pmm_lock, &flags);
    if (i < NF) r = refs[i];
    spin_unlock_irqrestore(&pmm_lock, flags);
    return r;
}

int pmm_cow_claim(uint64_t a) {
    if (a < LOW_RESERVE) return -1;
    size_t i = a / 4096;
    uint64_t flags;
    int r = -1;
    spin_lock_irqsave(&pmm_lock, &flags);
    if (i < NF && refs[i]) {
        if (refs[i] == 1) {
            r = 1;
        } else if (refs[i] < 0xFFFFFFFFu) {
            refs[i]++;
            r = 0;
        }
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    return r;
}

void pmm_cow_release(uint64_t a) {
    pmm_free(a);
}

void pmm_free_order(uint64_t a, unsigned int order) {
    if (order > MAX_ORDER || a < LOW_RESERVE || (a & 4095))
        return;
    size_t pfn = a / 4096;
    size_t pages = 1ULL << order;
    if (pfn + pages > NF || (pfn & (pages - 1)))
        return;
    uint64_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    if (!buddy_ready)
        buddy_build_locked();
    if (order == 0) {
        if (refs[pfn]) {
            if (--refs[pfn] == 0)
                free_block_locked(pfn, 0);
        }
    } else {
        int ok = 1;
        for (size_t k = 0; k < pages; k++) {
            if (page_free(pfn + k) || refs[pfn + k] != 1) {
                ok = 0;
                break;
            }
        }
        if (ok)
            free_block_locked(pfn, order);
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
}

void pmm_free(uint64_t a) {
    pmm_free_order(a, 0);
}

void pmm_stats(uint64_t *total, uint64_t *free_pages_out) {
    uint64_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    *total = managed_pages;
    *free_pages_out = free_pages;
    spin_unlock_irqrestore(&pmm_lock, flags);
}

uint64_t pmm_alloc_contig_top(size_t pages, uint64_t min_addr, uint64_t max_addr) {
    if (!pages || pages > NF)
        return 0;
    size_t hi = max_addr / 4096;
    size_t lo = min_addr / 4096;
    if (hi > NF) hi = NF;
    if (lo > NF) lo = NF;
    if (hi <= lo || pages > hi - lo)
        return 0;
    uint64_t flags;
    uint64_t result = 0;
    spin_lock_irqsave(&pmm_lock, &flags);
    if (!buddy_ready)
        buddy_build_locked();
    size_t run = 0;
    size_t start = 0;
    int found = 0;
    for (size_t i = hi; i > lo; i--) {
        size_t idx = i - 1;
        if (page_free(idx)) {
            run++;
            if (run == pages) {
                start = idx;
                found = 1;
                break;
            }
        } else {
            run = 0;
        }
    }
    if (found) {
        int ok = 1;
        for (size_t k = 0; k < pages; k++) {
            if (!buddy_take_pfn_locked(start + k)) {
                for (size_t j = 0; j < k; j++)
                    buddy_insert_locked(start + j, 0);
                ok = 0;
                break;
            }
        }
        if (!ok) {
            found = 0;
        } else {
            for (size_t k = 0; k < pages; k++) {
                size_t p = start + k;
                page_mark_used(p);
                refs[p] = 1;
            }
            free_pages -= pages;
            result = (uint64_t)start * 4096;
        }
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    if (!result && !oom_reported) {
        oom_reported = 1;
        con_puts("[PMM] Out of physical memory!\n");
    }
    return result;
}

#endif
