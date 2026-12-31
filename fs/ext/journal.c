#include "ext.h"
#include <drivers/blkdev.h>

#define JBD2_MAGIC 0xC03B3998u
#define JBD2_DESCRIPTOR 1
#define JBD2_COMMIT 2
#define JBD2_REVOKE 5

#define JBD2_FLAG_ESCAPE 0x0001
#define JBD2_FLAG_SAME_UUID 0x0002
#define JBD2_FLAG_DELETED 0x0004
#define JBD2_FLAG_LAST_TAG 0x0008

#define JBD2_INCOMPAT_64BIT 0x0002
#define JBD2_INCOMPAT_CSUM_V2 0x0008
#define JBD2_INCOMPAT_CSUM_V3 0x0010

extern int bcache_invalidate(const void *dev, uint64_t disk_block);

struct jtag {
    uint32_t blk;
    uint16_t flags;
};

struct jrevoke {
    uint32_t blk;
    uint32_t seq;
    int used;
};

static uint32_t jbe32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t jbe16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static int tid_gt(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) > 0;
}

static uint32_t jnext(uint32_t b, uint32_t first, uint32_t maxlen)
{
    b++;
    if (b >= maxlen)
        b = first;
    return b;
}

static int jread(struct ext_sb *s, uint8_t *jin, uint32_t jblk, void *buf)
{
    uint32_t pb = ext_get_iblock(s, 8, jin, jblk, 0);
    if (!pb)
        return -1;
    return rb(s, (uint64_t)pb * s->bs, buf, s->bs);
}

static int jrevoked(struct jrevoke *rv, uint32_t n, uint32_t blk, uint32_t seq)
{
    for (uint32_t i = 0; i < n; i++) {
        if (rv[i].used && rv[i].blk == blk && !tid_gt(seq, rv[i].seq))
            return 1;
    }
    return 0;
}

static void jrevoke_add(struct jrevoke *rv, uint32_t *n, uint32_t cap, uint32_t blk, uint32_t seq)
{
    for (uint32_t i = 0; i < *n; i++) {
        if (rv[i].used && rv[i].blk == blk) {
            if (tid_gt(seq, rv[i].seq))
                rv[i].seq = seq;
            return;
        }
    }
    if (*n >= cap)
        return;
    rv[*n].blk = blk;
    rv[*n].seq = seq;
    rv[*n].used = 1;
    (*n)++;
}

void ext_journal_replay(struct ext_sb *s)
{
    if (!(s->compat & EXT_COMPAT_HAS_JOURNAL))
        return;

    uint8_t *jin = kmalloc(s->inode_size);
    if (!jin)
        return;
    if (ext_read_inode(s, 8, jin)) {
        kfree(jin);
        return;
    }

    uint8_t *jb = kmalloc(s->bs);
    if (!jb) {
        kfree(jin);
        return;
    }
    if (jread(s, jin, 0, jb)) {
        kfree(jb);
        kfree(jin);
        return;
    }
    if (jbe32(jb) != JBD2_MAGIC) {
        kfree(jb);
        kfree(jin);
        return;
    }
    uint32_t jbs = jbe32(jb + 0x0C);
    uint32_t maxlen = jbe32(jb + 0x10);
    uint32_t first = jbe32(jb + 0x14);
    uint32_t seq = jbe32(jb + 0x18);
    uint32_t start = jbe32(jb + 0x1C);
    uint32_t jincompat = jbe32(jb + 0x28);

    if (start == 0 || maxlen < 4 || first == 0 || first >= maxlen || start < first ||
        start >= maxlen || jbs != s->bs) {
        kfree(jb);
        kfree(jin);
        return;
    }

    int csum3 = !!(jincompat & JBD2_INCOMPAT_CSUM_V3);
    int csum2 = !!(jincompat & JBD2_INCOMPAT_CSUM_V2);
    int is64 = !!(jincompat & JBD2_INCOMPAT_64BIT);
    uint32_t tagbytes = csum3 ? 16 : (uint32_t)(8 + (csum2 ? 2 : 0) + (is64 ? 4 : 0));

    uint32_t ntags_max = s->bs / 8 + 1;
    struct jtag *tags = kmalloc(sizeof(struct jtag) * ntags_max);
    uint8_t *db = kmalloc(s->bs);
    struct jrevoke *rv = kmalloc(sizeof(struct jrevoke) * maxlen);
    if (!tags || !db || !rv) {
        if (tags)
            kfree(tags);
        if (db)
            kfree(db);
        if (rv)
            kfree(rv);
        kfree(jb);
        kfree(jin);
        return;
    }
    memset(rv, 0, sizeof(struct jrevoke) * maxlen);
    uint32_t nrv = 0;

    uint8_t *sb0 = kmalloc(s->bs);
    if (!sb0) {
        kfree(tags);
        kfree(db);
        kfree(rv);
        kfree(jb);
        kfree(jin);
        return;
    }
    memcpy(sb0, jb, s->bs);

    uint32_t blk = start;
    uint32_t guard = 0;
    uint32_t guard_max = maxlen * 4 + 64;

    while (guard++ < guard_max) {
        if (jread(s, jin, blk, jb))
            break;
        if (jbe32(jb) != JBD2_MAGIC)
            break;
        uint32_t type = jbe32(jb + 4);
        uint32_t bseq = jbe32(jb + 8);
        if (bseq != seq)
            break;
        blk = jnext(blk, first, maxlen);

        if (type == JBD2_DESCRIPTOR) {
            int off = 12;
            uint32_t n = 0;
            while (off + (int)tagbytes <= (int)s->bs && n < ntags_max) {
                uint32_t bn;
                uint16_t fl;
                if (csum3) {
                    fl = (uint16_t)jbe32(jb + off + 4);
                    bn = jbe32(jb + off);
                } else {
                    bn = jbe32(jb + off);
                    fl = jbe16(jb + off + 6);
                }
                off += (int)tagbytes;
                if (!(fl & JBD2_FLAG_SAME_UUID))
                    off += 16;
                tags[n].blk = bn;
                tags[n].flags = fl;
                n++;
                if (fl & JBD2_FLAG_LAST_TAG)
                    break;
            }
            for (uint32_t i = 0; i < n; i++) {
                if (jread(s, jin, blk, db))
                    goto replay_done;
                blk = jnext(blk, first, maxlen);
                if (tags[i].flags & JBD2_FLAG_DELETED)
                    continue;
                if (jrevoked(rv, nrv, tags[i].blk, seq))
                    continue;
                if (tags[i].blk >= s->blocks)
                    continue;
                if (tags[i].flags & JBD2_FLAG_ESCAPE) {
                    db[0] = 0xC0;
                    db[1] = 0x3B;
                    db[2] = 0x39;
                    db[3] = 0x98;
                }
                wb(s, (uint64_t)tags[i].blk * s->bs, db, s->bs);
                bcache_invalidate(s->dev, (uint64_t)tags[i].blk * s->bs);
            }
            continue;
        }
        if (type == JBD2_REVOKE) {
            uint32_t count = jbe32(jb + 12);
            if (count > s->bs)
                count = s->bs;
            for (uint32_t off = 16; off + 4 <= count; off += 4)
                jrevoke_add(rv, &nrv, maxlen, jbe32(jb + off), seq);
            continue;
        }
        if (type == JBD2_COMMIT) {
            seq++;
            continue;
        }
        break;
    }

replay_done:
    ext_wr32(sb0 + 0x18, seq);
    ext_wr32(sb0 + 0x1C, 0);
    uint32_t jp = ext_get_iblock(s, 8, jin, 0, 0);
    if (jp) {
        wb(s, (uint64_t)jp * s->bs, sb0, s->bs);
        bcache_invalidate(s->dev, (uint64_t)jp * s->bs);
    }

    kfree(sb0);
    kfree(tags);
    kfree(db);
    kfree(rv);
    kfree(jb);
    kfree(jin);
}
