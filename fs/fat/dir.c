#include "fat.h"
#include <drivers/blkdev.h>
#include <kernel/syscall.h>

#define LFN_MAX 20

static char fat_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static void fat_name(const uint8_t *r, char *o)
{
    int i, n = 0;
    int lbase = (r[12] & 0x08) != 0;
    int lext = (r[12] & 0x10) != 0;
    for (i = 0; i < 8; i++)
        if (r[i] != ' ')
            o[n++] = lbase ? fat_lower(r[i]) : r[i];
    if (r[8] != ' ') {
        o[n++] = '.';
        for (i = 8; i < 11; i++)
            if (r[i] != ' ')
                o[n++] = lext ? fat_lower(r[i]) : r[i];
    }
    o[n] = 0;
}

static uint8_t lfn_sum(const uint8_t *n)
{
    uint8_t s = 0;
    for (int i = 0; i < 11; i++)
        s = (uint8_t)(((s & 1) ? 0x80 : 0) + (s >> 1) + n[i]);
    return s;
}

static void lfn_part(const uint8_t *e, char *buf)
{
    int ord = e[0] & 0x1F;
    if (ord < 1 || ord > LFN_MAX)
        return;
    int base = (ord - 1) * 13;
    static const int off[3] = {1, 14, 28};
    static const int cnt[3] = {5, 6, 2};
    int k = 0;
    for (int r = 0; r < 3; r++) {
        for (int i = 0; i < cnt[r]; i++) {
            uint16_t c = e[off[r] + i * 2] | (e[off[r] + i * 2 + 1] << 8);
            if (c == 0 || c == 0xFFFF)
                buf[base + k] = 0;
            else if (c < 0x80)
                buf[base + k] = (char)c;
            else
                buf[base + k] = '?';
            k++;
        }
    }
}

static int name_needs_lfn(const char *name)
{
    int dots = 0;
    int base = 0, ext = 0;
    int seen_dot = 0;
    for (const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '.') {
            dots++;
            if (dots > 1)
                return 1;
            seen_dot = 1;
            continue;
        }
        if (c < 0x20 || c > 0x7E)
            return 1;
        if (c == ' ' || c == '"' || c == '*' || c == '+' || c == ',' || c == '/' ||
            c == ':' || c == ';' || c == '<' || c == '=' || c == '>' || c == '?' ||
            c == '[' || c == '\\' || c == ']' || c == '|')
            return 1;
        if (c >= 'a' && c <= 'z')
            return 1;
        if (seen_dot)
            ext++;
        else
            base++;
    }
    if (base == 0)
        return 1;
    return base > 8 || ext > 3;
}

static void make_lfn_short(const char *name, uint8_t *out)
{
    for (int i = 0; i < 11; i++)
        out[i] = ' ';
    uint32_t h = 2166136261u;
    for (const char *p = name; *p; p++)
        h = (h ^ (unsigned char)*p) * 16777619u;
    const char *dot = strrchr(name, '.');
    int o = 0;
    for (const char *p = name; p < (dot ? dot : name + strlen(name)) && o < 6; p++) {
        char c = *p;
        if (c >= 'a' && c <= 'z')
            c -= 32;
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            c = '_';
        out[o++] = c;
    }
    while (o < 6)
        out[o++] = '_';
    out[6] = '~';
    out[7] = "0123456789ABCDEF"[h & 15];
    if (dot) {
        o = 8;
        for (const char *p = dot + 1; *p && o < 11; p++) {
            char c = *p;
            if (c >= 'a' && c <= 'z')
                c -= 32;
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
                c = '_';
            out[o++] = c;
        }
    }
}

static int build_lfn(const char *name, const uint8_t *shortnm, uint8_t (*out)[32])
{
    int n = 0;
    uint16_t u[256];
    while (name[n] && n < 255) {
        u[n] = (unsigned char)name[n];
        n++;
    }
    if (n == 0)
        return 0;
    int nl = (n + 12) / 13;
    if (nl > LFN_MAX)
        return -1;
    uint8_t sum = lfn_sum(shortnm);
    static const int off[3] = {1, 14, 28};
    static const int cnt[3] = {5, 6, 2};
    for (int seq = nl; seq >= 1; seq--) {
        uint8_t *e = out[nl - seq];
        memset(e, 0, 32);
        e[0] = (uint8_t)seq;
        if (seq == nl)
            e[0] |= 0x40;
        e[11] = 0x0F;
        e[13] = sum;
        int base = (seq - 1) * 13;
        int k = 0;
        for (int r = 0; r < 3; r++) {
            for (int i = 0; i < cnt[r]; i++) {
                int pos = base + k;
                uint16_t c;
                if (pos < n)
                    c = u[pos];
                else if (pos == n)
                    c = 0;
                else
                    c = 0xFFFF;
                e[off[r] + i * 2] = c & 0xFF;
                e[off[r] + i * 2 + 1] = c >> 8;
                k++;
            }
        }
    }
    return nl;
}

static int dir_find(struct fat_sb *s, uint32_t cl, uint32_t rsec, uint32_t rsecs, const char *name,
                    uint8_t *isdir, uint32_t *size, uint32_t *fcl, uint64_t *eoff)
{
    uint32_t c = cl;
    uint32_t sec_idx = 0;
    char lbuf[256];
    int lact = 0;
    uint8_t lsum = 0;
    memset(lbuf, 0, sizeof(lbuf));

    while ((c >= 2 && c < 0x0FFFFFF8) || (rsec > 0 && sec_idx < rsecs)) {
        if (rsec > 0) {
            fat_read_sector(s, rsec + sec_idx, fat_sec_buf, 1);
            sec_idx++;
        } else {
            fat_read_cl(s, c, fat_sec_buf);
        }

        int per = s->bps / 32;
        for (int i = 0; i < per; i++) {
            uint8_t *e = fat_sec_buf + i * 32;
            if (e[0] == 0)
                return 0;
            if (e[0] == 0xE5) {
                lact = 0;
                continue;
            }
            if (e[11] == 0x0F) {
                if (e[0] & 0x40) {
                    memset(lbuf, 0, sizeof(lbuf));
                    lact = 1;
                }
                if (lact) {
                    lfn_part(e, lbuf);
                    lsum = e[13];
                }
                continue;
            }
            if (e[0] == 0x2E)
                continue;

            char nm[16];
            fat_name(e, nm);
            int match = !strcasecmp(nm, name);
            if (!match && lact && lfn_sum(e) == lsum && !strcasecmp(lbuf, name))
                match = 1;
            lact = 0;
            if (!match)
                continue;

            *isdir = (e[11] & 0x10) != 0;
            *size = e[28] | (e[29] << 8) | (e[30] << 16) | ((uint32_t)e[31] << 24);
            *fcl = (e[20] << 16) | (e[21] << 24) | e[26] | (e[27] << 8);

            if (rsec > 0) {
                *eoff = (uint64_t)(rsec + sec_idx - 1) * s->bps + i * 32;
            } else {
                *eoff = (uint64_t)fat_cl_sec(s, c) * s->bps + i * 32;
            }
            return 1;
        }
        if (rsec == 0)
            c = fat_next_cl(s, c);
    }
    return 0;
}

int fat_resolve(struct fat_sb *s, const char *path, uint8_t *isdir, uint32_t *size, uint32_t *fcl,
                uint64_t *eoff, uint32_t *rsec, uint32_t *rsecs)
{
    uint32_t cl = s->rootcl;
    uint32_t rs = s->root_sec;
    uint32_t rsecs_val = (rs > 0) ? (s->root_ents * 32 + s->bps - 1) / s->bps : 0;

    *fcl = cl;
    *isdir = 1;
    *size = 0;
    *eoff = 0;
    *rsec = rs;
    *rsecs = rsecs_val;

    const char *p = path;
    while (*p == '/')
        p++;
    if (!*p)
        return 1;

    char part[128];
    while (*p) {
        int i = 0;
        while (p[i] && p[i] != '/')
            i++;
        if (i >= (int)sizeof(part))
            return 0;
        memcpy(part, p, i);
        part[i] = 0;

        if (part[0] == '.' && part[1] == '\0') {
            p += i;
            while (*p == '/')
                p++;
            continue;
        }
        uint8_t d;
        uint32_t sz, ncl;
        uint64_t eo;
        if (!dir_find(s, cl, rs, rsecs_val, part, &d, &sz, &ncl, &eo))
            return 0;

        cl = ncl;
        rs = 0;
        rsecs_val = 0;

        *fcl = cl;
        *isdir = d;
        *size = sz;
        *eoff = eo;
        *rsec = rs;
        *rsecs = rsecs_val;
        p += i;
        while (*p == '/')
            p++;
    }
    return 1;
}

static void make83(const char *name, uint8_t *out)
{
    for (int i = 0; i < 11; i++)
        out[i] = ' ';
    int o = 0;
    const char *p = name;
    while (*p && *p != '.' && o < 8) {
        char c = *p++;
        if (c >= 'a' && c <= 'z')
            c -= 32;
        out[o++] = c;
    }
    const char *d = name;
    while (*d && *d != '.')
        d++;
    if (*d) {
        d++;
        o = 8;
        while (*d && o < 11) {
            char c = *d++;
            if (c >= 'a' && c <= 'z')
                c -= 32;
            out[o++] = c;
        }
    }
}

int fat_create(void *sbp, const char *path)
{
    struct fat_sb *s = sbp;
    const char *last = path;
    uint8_t d;
    uint32_t sz, cl, rsec, rsecs;
    uint64_t eo;
    if (fat_resolve(s, path, &d, &sz, &cl, &eo, &rsec, &rsecs)) {
        return -EEXIST;
    }
    for (const char *q = path; *q; q++)
        if (*q == '/')
            last = q + 1;

    char parent[128];
    int plen = last - path;
    if (plen > 0 && path[plen - 1] == '/')
        plen--;
    memcpy(parent, path, plen);
    parent[plen] = 0;

    char leaf[128];
    int i = 0;
    for (i = 0; last[i] && last[i] != '/'; i++)
        leaf[i] = last[i];
    leaf[i] = 0;
    if (!fat_resolve(s, parent[0] ? parent : "/", &d, &sz, &cl, &eo, &rsec, &rsecs) || !d)
        return -1;

    uint8_t nm[11];
    int lfn = name_needs_lfn(leaf);
    if (lfn)
        make_lfn_short(leaf, nm);
    else
        make83(leaf, nm);

    uint8_t le[LFN_MAX][32];
    int nl = 0;
    if (lfn) {
        nl = build_lfn(leaf, nm, le);
        if (nl < 1)
            return -1;
    }
    int need = nl + 1;
    uint64_t offs[LFN_MAX + 1];
    int have = 0;
    int was_end = 0;

    uint32_t c = cl;
    uint32_t sec_idx = 0;

    while ((c >= 2 && c < 0x0FFFFFF8) || (rsec > 0 && sec_idx < rsecs)) {
        if (rsec > 0) {
            fat_read_sector(s, rsec + sec_idx, fat_sec_buf, 1);
            sec_idx++;
        } else {
            fat_read_cl(s, c, fat_sec_buf);
        }

        int per = s->bps / 32;
        for (i = 0; i < per; i++) {
            uint8_t *e = fat_sec_buf + i * 32;
            if (e[0] == 0x00 || e[0] == 0xE5) {
                if (have == 0)
                    was_end = (e[0] == 0x00);
                offs[have++] = (rsec > 0)
                                   ? (uint64_t)(rsec + sec_idx - 1) * s->bps + i * 32
                                   : (uint64_t)fat_cl_sec(s, c) * s->bps + i * 32;
                if (have < need)
                    continue;

                for (int k = 0; k < nl; k++)
                    s->dev->write(s->dev, offs[k], le[k], 32);

                uint8_t ne[32];
                memset(ne, 0, 32);
                for (int k = 0; k < 11; k++)
                    ne[k] = nm[k];
                ne[11] = 0x20;
                s->dev->write(s->dev, offs[nl], ne, 32);
                if (was_end && nl == 0) {
                    uint8_t z = 0;
                    s->dev->write(s->dev, offs[nl] + 32, &z, 1);
                }
                return 0;
            }
            have = 0;
        }
        if (rsec == 0)
            c = fat_next_cl(s, c);
    }
    return -1;
}

int fat_readdir(void *sbp, const char *path, int idx, struct fs_dirent *out)
{
    struct fat_sb *s = sbp;
    uint8_t d;
    uint32_t sz, cl, rsec, rsecs;
    uint64_t eo;
    if (!fat_resolve(s, path, &d, &sz, &cl, &eo, &rsec, &rsecs) || !d)
        return -1;

    uint32_t c = cl;
    uint32_t sec_idx = 0;
    int n = 0;
    char lbuf[256];
    int lact = 0;
    uint8_t lsum = 0;
    memset(lbuf, 0, sizeof(lbuf));

    while ((c >= 2 && c < 0x0FFFFFF8) || (rsec > 0 && sec_idx < rsecs)) {
        if (rsec > 0) {
            fat_read_sector(s, rsec + sec_idx, fat_sec_buf, 1);
            sec_idx++;
        } else {
            fat_read_cl(s, c, fat_sec_buf);
        }

        int per = s->bps / 32;
        for (int i = 0; i < per; i++) {
            uint8_t *e = fat_sec_buf + i * 32;
            if (e[0] == 0)
                return -1;
            if (e[0] == 0xE5) {
                lact = 0;
                continue;
            }
            if (e[11] == 0x0F) {
                if (e[0] & 0x40) {
                    memset(lbuf, 0, sizeof(lbuf));
                    lact = 1;
                }
                if (lact) {
                    lfn_part(e, lbuf);
                    lsum = e[13];
                }
                continue;
            }
            if (e[0] == 0x2E) {
                lact = 0;
                continue;
            }

            int use = lact && lfn_sum(e) == lsum;
            if (n++ == idx) {
                if (use)
                    memcpy(out->name, lbuf, sizeof(out->name));
                else
                    fat_name(e, out->name);
                out->name[sizeof(out->name) - 1] = 0;
                out->is_dir = (e[11] & 0x10) != 0;
                out->size = e[28] | (e[29] << 8) | (e[30] << 16) | ((uint32_t)e[31] << 24);
                out->mode = out->is_dir ? 0755 : 0644;
                out->uid = 0;
                out->gid = 0;
                return 0;
            }
            lact = 0;
        }
        if (rsec == 0)
            c = fat_next_cl(s, c);
    }
    return -1;
}

int fat_unlink(void *sbp, const char *path)
{
    struct fat_sb *s = sbp;

    const char *last_slash = strrchr(path, '/');
    char parent[256], name[256];

    if (!last_slash) {
        strcpy(parent, "/");
        strcpy(name, path);
    } else {
        size_t plen = last_slash - path;
        if (plen == 0) {
            strcpy(parent, "/");
        } else {
            memcpy(parent, path, plen);
            parent[plen] = 0;
        }
        strcpy(name, last_slash + 1);
    }

    uint8_t d;
    uint32_t sz, cl, rsec, rsecs;
    uint64_t eo;
    if (!fat_resolve(s, parent, &d, &sz, &cl, &eo, &rsec, &rsecs) || !d)
        return -1;

    uint32_t c = cl;
    uint32_t sec_idx = 0;
    char lbuf[256];
    uint64_t loff[LFN_MAX];
    int lcnt = 0;
    int lact = 0;
    uint8_t lsum = 0;
    memset(lbuf, 0, sizeof(lbuf));

    while ((c >= 2 && c < 0x0FFFFFF8) || (rsec > 0 && sec_idx < rsecs)) {
        if (rsec > 0) {
            fat_read_sector(s, rsec + sec_idx, fat_sec_buf, 1);
            sec_idx++;
        } else {
            fat_read_cl(s, c, fat_sec_buf);
        }

        int per = s->bps / 32;
        for (int i = 0; i < per; i++) {
            uint8_t *e = fat_sec_buf + i * 32;
            if (e[0] == 0)
                return -ENOENT;
            uint64_t off = (rsec > 0)
                               ? (uint64_t)(rsec + sec_idx - 1) * s->bps + i * 32
                               : (uint64_t)fat_cl_sec(s, c) * s->bps + i * 32;
            if (e[0] == 0xE5) {
                lact = 0;
                lcnt = 0;
                continue;
            }
            if (e[11] == 0x0F) {
                if (e[0] & 0x40) {
                    memset(lbuf, 0, sizeof(lbuf));
                    lact = 1;
                    lcnt = 0;
                }
                if (lact && lcnt < LFN_MAX) {
                    lfn_part(e, lbuf);
                    lsum = e[13];
                    loff[lcnt++] = off;
                }
                continue;
            }
            if (e[0] == 0x2E) {
                lact = 0;
                lcnt = 0;
                continue;
            }

            char nm[16];
            fat_name(e, nm);
            int match = !strcasecmp(nm, name);
            if (!match && lact && lfn_sum(e) == lsum && !strcasecmp(lbuf, name))
                match = 1;
            if (!match) {
                lact = 0;
                lcnt = 0;
                continue;
            }
            if (e[11] & 0x10)
                return -EISDIR;

            e[0] = 0xE5;
            s->dev->write(s->dev, off, e, 32);
            for (int k = 0; k < lcnt; k++) {
                uint8_t x = 0xE5;
                s->dev->write(s->dev, loff[k], &x, 1);
            }

            uint32_t fcl = (e[20] << 16) | (e[21] << 24) | e[26] | (e[27] << 8);
            if (fcl >= 2) {
                uint32_t next = fcl;
                while (next >= 2 && next < 0x0FFFFFF8) {
                    uint32_t nx = fat_next_cl(s, next);
                    fat_set_fat(s, next, 0);
                    next = nx;
                }
            }
            return 0;
        }
        if (rsec == 0)
            c = fat_next_cl(s, c);
    }
    return -1;
}

int fat_mkdir(void *sbp, const char *path, uint32_t mode)
{
    struct fat_sb *s = sbp;
    (void)mode;

    const char *last_slash = strrchr(path, '/');
    char parent[256], name[256];

    if (!last_slash) {
        strcpy(parent, "/");
        strcpy(name, path);
    } else {
        size_t plen = last_slash - path;
        if (plen == 0) {
            strcpy(parent, "/");
        } else {
            memcpy(parent, path, plen);
            parent[plen] = 0;
        }
        strcpy(name, last_slash + 1);
    }

    uint8_t d;
    uint32_t sz, cl, rsec, rsecs;
    uint64_t eo;
    if (!fat_resolve(s, parent, &d, &sz, &cl, &eo, &rsec, &rsecs) || !d)
        return -1;

    uint32_t new_cl = fat_alloc_cl(s);
    if (!new_cl)
        return -1;

    uint8_t dir_buf[8192] = {0};

    memcpy(dir_buf, ".          ", 11);
    dir_buf[11] = 0x10;

    memcpy(dir_buf + 32, "..         ", 11);
    dir_buf[32 + 11] = 0x10;

    fat_write_cl(s, new_cl, dir_buf);

    uint8_t nm[11];
    int lfn = name_needs_lfn(name);
    if (lfn)
        make_lfn_short(name, nm);
    else
        make83(name, nm);

    uint8_t le[LFN_MAX][32];
    int nl = 0;
    if (lfn) {
        nl = build_lfn(name, nm, le);
        if (nl < 1) {
            fat_set_fat(s, new_cl, 0);
            return -1;
        }
    }
    int need = nl + 1;
    uint64_t offs[LFN_MAX + 1];
    int have = 0;
    int was_end = 0;

    uint32_t c = cl;
    uint32_t sec_idx = 0;

    while ((c >= 2 && c < 0x0FFFFFF8) || (rsec > 0 && sec_idx < rsecs)) {
        if (rsec > 0) {
            fat_read_sector(s, rsec + sec_idx, fat_sec_buf, 1);
            sec_idx++;
        } else {
            fat_read_cl(s, c, fat_sec_buf);
        }

        int per = s->bps / 32;
        for (int i = 0; i < per; i++) {
            uint8_t *e = fat_sec_buf + i * 32;
            if (e[0] == 0x00 || e[0] == 0xE5) {
                if (have == 0)
                    was_end = (e[0] == 0x00);
                offs[have++] = (rsec > 0)
                                   ? (uint64_t)(rsec + sec_idx - 1) * s->bps + i * 32
                                   : (uint64_t)fat_cl_sec(s, c) * s->bps + i * 32;
                if (have < need)
                    continue;

                for (int k = 0; k < nl; k++)
                    s->dev->write(s->dev, offs[k], le[k], 32);

                uint8_t ne[32];
                memset(ne, 0, 32);
                memcpy(ne, nm, 11);
                ne[11] = 0x10;
                ne[26] = new_cl & 0xFF;
                ne[27] = (new_cl >> 8) & 0xFF;
                ne[20] = (new_cl >> 16) & 0xFF;
                ne[21] = (new_cl >> 24) & 0xFF;
                s->dev->write(s->dev, offs[nl], ne, 32);

                if (was_end && nl == 0) {
                    uint8_t z = 0;
                    s->dev->write(s->dev, offs[nl] + 32, &z, 1);
                }
                return 0;
            }
            have = 0;
        }
        if (rsec == 0)
            c = fat_next_cl(s, c);
    }

    fat_set_fat(s, new_cl, 0);
    return -1;
}

int fat_rmdir(void *sbp, const char *path)
{
    struct fat_sb *s = sbp;

    uint8_t d;
    uint32_t sz, cl, rsec, rsecs;
    uint64_t eo;
    if (!fat_resolve(s, path, &d, &sz, &cl, &eo, &rsec, &rsecs) || !d)
        return -1;

    uint32_t target_cl = cl;
    uint32_t c = cl;
    int entry_count = 0;

    while (c >= 2 && c < 0x0FFFFFF8) {
        fat_read_cl(s, c, fat_sec_buf);

        int per = s->bps / 32;
        for (int i = 0; i < per; i++) {
            uint8_t *e = fat_sec_buf + i * 32;
            if (e[0] == 0)
                break;
            if (e[0] == 0xE5 || e[11] == 0x0F)
                continue;
            if (e[0] == 0x2E)
                continue;

            entry_count++;
        }

        c = fat_next_cl(s, c);
    }

    if (entry_count > 0)
        return -1;

    const char *last_slash = strrchr(path, '/');
    char parent[256], name[256];

    if (!last_slash) {
        strcpy(parent, "/");
        strcpy(name, path);
    } else {
        size_t plen = last_slash - path;
        if (plen == 0) {
            strcpy(parent, "/");
        } else {
            memcpy(parent, path, plen);
            parent[plen] = 0;
        }
        strcpy(name, last_slash + 1);
    }

    if (!fat_resolve(s, parent, &d, &sz, &cl, &eo, &rsec, &rsecs) || !d)
        return -1;

    c = cl;
    uint32_t sec_idx = 0;
    char lbuf[256];
    uint64_t loff[LFN_MAX];
    int lcnt = 0;
    int lact = 0;
    uint8_t lsum = 0;
    memset(lbuf, 0, sizeof(lbuf));

    while ((c >= 2 && c < 0x0FFFFFF8) || (rsec > 0 && sec_idx < rsecs)) {
        if (rsec > 0) {
            fat_read_sector(s, rsec + sec_idx, fat_sec_buf, 1);
            sec_idx++;
        } else {
            fat_read_cl(s, c, fat_sec_buf);
        }

        int per = s->bps / 32;
        for (int i = 0; i < per; i++) {
            uint8_t *e = fat_sec_buf + i * 32;
            if (e[0] == 0)
                return -1;
            uint64_t off = (rsec > 0)
                               ? (uint64_t)(rsec + sec_idx - 1) * s->bps + i * 32
                               : (uint64_t)fat_cl_sec(s, c) * s->bps + i * 32;
            if (e[0] == 0xE5) {
                lact = 0;
                lcnt = 0;
                continue;
            }
            if (e[11] == 0x0F) {
                if (e[0] & 0x40) {
                    memset(lbuf, 0, sizeof(lbuf));
                    lact = 1;
                    lcnt = 0;
                }
                if (lact && lcnt < LFN_MAX) {
                    lfn_part(e, lbuf);
                    lsum = e[13];
                    loff[lcnt++] = off;
                }
                continue;
            }
            if (e[0] == 0x2E) {
                lact = 0;
                lcnt = 0;
                continue;
            }

            char nm[16];
            fat_name(e, nm);
            int match = !strcasecmp(nm, name);
            if (!match && lact && lfn_sum(e) == lsum && !strcasecmp(lbuf, name))
                match = 1;
            if (!match) {
                lact = 0;
                lcnt = 0;
                continue;
            }

            e[0] = 0xE5;
            s->dev->write(s->dev, off, e, 32);
            for (int k = 0; k < lcnt; k++) {
                uint8_t x = 0xE5;
                s->dev->write(s->dev, loff[k], &x, 1);
            }

            uint32_t next = target_cl;
            while (next >= 2 && next < 0x0FFFFFF8) {
                uint32_t n = fat_next_cl(s, next);
                fat_set_fat(s, next, 0);
                next = n;
            }
            return 0;
        }
        if (rsec == 0)
            c = fat_next_cl(s, c);
    }

    return -1;
}
