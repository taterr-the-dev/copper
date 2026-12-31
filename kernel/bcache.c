#include <autoconf.h>
#include <drivers/blkdev.h>
#include <kernel/string.h>
#include <kernel/kmalloc.h>
#include <kernel/types.h>
#include <kernel/spinlock.h>

#define BCACHE_SIZE 256
#define BCACHE_WAYS 4
#define BCACHE_SETS (BCACHE_SIZE / BCACHE_WAYS)
#define BLOCK_SIZE 4096
#define BCACHE_RA 4

struct bcache_entry {
    int valid;
    const void *dev;
    uint64_t disk_block;
    uint32_t len;
    uint8_t data[BLOCK_SIZE];
    uint32_t last_used;
};

static struct bcache_entry *cache = NULL;
static uint32_t tick = 0;
DEFINE_SPINLOCK(bcache_lock);

static uint32_t bcache_hash(const void *dev, uint64_t disk_block, uint32_t len) {
    uint64_t h = (uint64_t)(uintptr_t)dev * 0x9E3779B97F4A7C15ULL;
    h ^= disk_block * 0xBF58476D1CE4E5B9ULL;
    h ^= (uint64_t)len * 0x94D049BB133111EBULL;
    h ^= h >> 33;
    return (uint32_t)h & (BCACHE_SETS - 1);
}

static int bcache_find_locked(const void *dev, uint64_t disk_block, uint32_t len) {
    uint32_t set = bcache_hash(dev, disk_block, len);
    int base = (int)set * BCACHE_WAYS;
    for (int i = 0; i < BCACHE_WAYS; i++) {
        struct bcache_entry *e = &cache[base + i];
        if (e->valid && e->dev == dev && e->disk_block == disk_block &&
            e->len == len)
            return base + i;
    }
    return -1;
}

static int bcache_pick_locked(uint32_t set) {
    int base = (int)set * BCACHE_WAYS;
    for (int i = 0; i < BCACHE_WAYS; i++)
        if (!cache[base + i].valid)
            return base + i;
    int best = base;
    uint32_t oldest = cache[base].last_used;
    for (int i = 1; i < BCACHE_WAYS; i++) {
        if (cache[base + i].last_used < oldest) {
            oldest = cache[base + i].last_used;
            best = base + i;
        }
    }
    return best;
}

void bcache_init(void) {
    spinlock_init(&bcache_lock);
    cache = kmalloc(sizeof(struct bcache_entry) * BCACHE_SIZE);
    if (cache) {
        memset(cache, 0, sizeof(struct bcache_entry) * BCACHE_SIZE);
    }
}

int bcache_read(const void *dev, uint64_t disk_block, void *buf, uint32_t len) {
    if (!cache || len == 0 || len > BLOCK_SIZE) return 0;
    uint64_t flags;
    int hit = 0;
    spin_lock_irqsave(&bcache_lock, &flags);
    tick++;
    int slot = bcache_find_locked(dev, disk_block, len);
    if (slot >= 0) {
        memcpy(buf, cache[slot].data, len);
        cache[slot].last_used = tick;
        hit = 1;
    }
    spin_unlock_irqrestore(&bcache_lock, flags);
    return hit;
}

static int bcache_contains(const void *dev, uint64_t disk_block, uint32_t len) {
    if (!cache) return 0;
    uint64_t flags;
    spin_lock_irqsave(&bcache_lock, &flags);
    int slot = bcache_find_locked(dev, disk_block, len);
    spin_unlock_irqrestore(&bcache_lock, flags);
    return slot >= 0;
}

void bcache_store(const void *dev, uint64_t disk_block, const void *buf, uint32_t len) {
    if (!cache || len == 0 || len > BLOCK_SIZE) return;
    uint64_t flags;
    spin_lock_irqsave(&bcache_lock, &flags);
    tick++;
    int slot = bcache_find_locked(dev, disk_block, len);
    if (slot < 0)
        slot = bcache_pick_locked(bcache_hash(dev, disk_block, len));
    if (slot >= 0) {
        cache[slot].valid = 1;
        cache[slot].dev = dev;
        cache[slot].disk_block = disk_block;
        cache[slot].len = len;
        memcpy(cache[slot].data, buf, len);
        cache[slot].last_used = tick;
    }
    spin_unlock_irqrestore(&bcache_lock, flags);
}

void bcache_readahead(const void *dev, uint64_t disk_block, uint32_t len, int n) {
    if (!cache || !dev || len == 0 || len > BLOCK_SIZE || n <= 0) return;
    uint8_t *tmp = kmalloc(len);
    if (!tmp) return;
    for (int i = 1; i <= n; i++) {
        uint64_t db = disk_block + (uint64_t)i * len;
        if (bcache_contains(dev, db, len))
            continue;
        struct blkdev *d = (struct blkdev *)dev;
        if (!d->read || d->read(d, db, tmp, len) != 0)
            break;
        bcache_store(dev, db, tmp, len);
    }
    kfree(tmp);
}

void bcache_invalidate(const void *dev, uint64_t disk_block) {
    if (!cache) return;
    uint64_t flags;
    spin_lock_irqsave(&bcache_lock, &flags);
    for (int i = 0; i < BCACHE_SIZE; i++) {
        if (cache[i].valid && cache[i].dev == dev && cache[i].disk_block == disk_block) {
            cache[i].valid = 0;
        }
    }
    spin_unlock_irqrestore(&bcache_lock, flags);
}
