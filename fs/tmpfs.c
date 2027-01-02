#include <autoconf.h>
#include <kernel/fs.h>
#include <kernel/kmalloc.h>
#include <kernel/string.h>
#include <kernel/syscall.h>

#define MAXT 64
struct tfile {
  char name[64];
  uint8_t *data;
  size_t size, cap;
  uint64_t ino;
  uint32_t mode;
  int used;
  int is_dir;
  int is_symlink;
  char target[1024];
};
static struct tfile tfs[MAXT];
static uint64_t next_tmp_ino = 2;

static const char *tname(const char *p) {
  if (strncmp(p, "/tmp/", 5) == 0) return p + 5;
  if (strcmp(p, "/tmp") == 0) return "";
  return p;
}

static int tfind(const char *n) {
  for (int i = 0; i < MAXT; i++) {
    if (tfs[i].used && strcmp(tfs[i].name, n) == 0)
      return i;
  }
  return -1;
}

static int talloc(void) {
  for (int i = 0; i < MAXT; i++) {
    if (!tfs[i].used) return i;
  }
  return -1;
}

static int tmp_open(void *sb, const char *path, struct fs_file *f) {
  (void)sb;
  int i = tfind(tname(path));
  if (i < 0) return -1;

  f->priv = (void *)(uint64_t)i;
  f->size = tfs[i].size;
  f->pos = 0;
  f->ino = tfs[i].ino;
  if (tfs[i].is_symlink) {
    f->mode = tfs[i].mode ? tfs[i].mode : 0120777;
    f->size = strlen(tfs[i].target);
  } else {
    f->mode = tfs[i].mode;
  }
  f->uid = 0;
  f->gid = 0;
  return 0;
}

static int64_t tmp_read(struct fs_file *f, void *out, size_t len) {
  int i = (int)(uint64_t)f->priv;
  uint8_t *o = out;
  size_t d = 0;
  while (d < len && f->pos < tfs[i].size) {
    o[d++] = tfs[i].data[f->pos++];
  }
  return d;
}

static int64_t tmp_write(struct fs_file *f, const void *in, size_t len) {
  int i = (int)(uint64_t)f->priv;
  const uint8_t *s = in;
  size_t need = f->pos + len;
  
  if (need > tfs[i].cap) {
    size_t nc = tfs[i].cap ? tfs[i].cap * 2 : 256;
    while (nc < need) nc *= 2;
    
    uint8_t *nd = kmalloc(nc);
    if (!nd) return -1;
    
    if (tfs[i].data) {
      memcpy(nd, tfs[i].data, tfs[i].size);
      kfree(tfs[i].data);
    }
    tfs[i].data = nd;
    tfs[i].cap = nc;
  }
  
  memcpy(tfs[i].data + f->pos, s, len);
  f->pos += len;
  if (f->pos > tfs[i].size) tfs[i].size = f->pos;
  f->size = tfs[i].size;
  return len;
}

static int tmp_create(void *sb, const char *path) {
  (void)sb;
  const char *n = tname(path);
  if (tfind(n) >= 0) return 0;
  
  int i = talloc();
  if (i < 0) return -1;
  
  tfs[i].used = 1;
  tfs[i].is_dir = 0;
  tfs[i].is_symlink = 0;
  tfs[i].mode = 0100644;
  tfs[i].target[0] = 0;
  tfs[i].size = 0;
  tfs[i].cap = 0;
  tfs[i].data = 0;
  tfs[i].ino = next_tmp_ino++;
  strncpy(tfs[i].name, n, sizeof(tfs[i].name) - 1);
  tfs[i].name[sizeof(tfs[i].name) - 1] = 0;
  return 0;
}

int tmp_unlink_path(const char *path) {
  int i = tfind(tname(path));
  if (i < 0)
    return -1;
  if (tfs[i].is_dir)
    return -21;

  if (tfs[i].data)
    kfree(tfs[i].data);
    
  tfs[i].used = 0;
  tfs[i].data = 0;
  tfs[i].size = tfs[i].cap = 0;
  return 0;
}

static int tmp_mkdir(void *sb, const char *path, uint32_t mode) {
  (void)sb;
  if (strcmp(path, "/tmp") == 0) return -EEXIST;

  const char *n = tname(path);
  if (!n[0]) return -EEXIST;
  if (strlen(n) >= sizeof(tfs[0].name)) return -ENAMETOOLONG;
  if (tfind(n) >= 0) return -EEXIST;

  int i = talloc();
  if (i < 0) return -ENOSPC;

  tfs[i].used = 1;
  tfs[i].is_dir = 1;
  tfs[i].is_symlink = 0;
  tfs[i].mode = 0040000 | (mode & 07777);
  tfs[i].target[0] = 0;
  tfs[i].size = 0;
  tfs[i].cap = 0;
  tfs[i].data = 0;
  tfs[i].ino = next_tmp_ino++;
  strncpy(tfs[i].name, n, sizeof(tfs[i].name) - 1);
  tfs[i].name[sizeof(tfs[i].name) - 1] = 0;
  return 0;
}

static int tmp_rmdir(void *sb, const char *path) {
  (void)sb;
  if (strcmp(path, "/tmp") == 0) return -1;

  const char *n = tname(path);
  int i = tfind(n);
  if (i < 0) return -1;
  if (!tfs[i].is_dir) return -1;

  size_t nlen = strlen(n);
  for (int j = 0; j < MAXT; j++) {
    if (tfs[j].used && j != i) {
      if (strncmp(tfs[j].name, n, nlen) == 0 && tfs[j].name[nlen] == '/') {
        return -1;
      }
    }
  }

  tfs[i].used = 0;
  if (tfs[i].data) kfree(tfs[i].data);
  tfs[i].data = 0;
  tfs[i].size = tfs[i].cap = 0;
  return 0;
}

static int tmp_readdir(void *sb, const char *path, int idx, struct fs_dirent *out) {
  (void)sb;
  const char *prefix = "";
  size_t plen = 0;

  if (strcmp(path, "/tmp") == 0 || strcmp(path, "/") == 0) {
    prefix = "";
    plen = 0;
  } else if (strncmp(path, "/tmp/", 5) == 0) {
    prefix = path + 5;
    plen = strlen(prefix);
  } else {
    return -1;
  }

  int c = -1;
  for (int i = 0; i < MAXT; i++) {
    if (!tfs[i].used) continue;

    if (plen == 0) {
      if (strchr(tfs[i].name, '/') != NULL) continue;
    } else {
      if (strncmp(tfs[i].name, prefix, plen) != 0) continue;
      if (tfs[i].name[plen] != '/') continue;
      if (strchr(tfs[i].name + plen + 1, '/') != NULL) continue;
    }

    c++;
    if (c == idx) {
      const char *final_name = tfs[i].name;
      if (plen > 0) final_name = tfs[i].name + plen + 1;
      
      strncpy(out->name, final_name, sizeof(out->name) - 1);
      out->is_dir = tfs[i].is_dir;
      out->size = tfs[i].is_symlink ? strlen(tfs[i].target) : tfs[i].size;
      out->mode = tfs[i].mode;
      out->uid = 0;
      out->gid = 0;
      return 0;
    }
  }
  return -1;
}

static int tmp_symlink_path(void *sb, const char *path, const char *target) {
  (void)sb;
  if (!path || !target || !target[0])
    return -ENOENT;
  const char *n = tname(path);
  if (!n[0])
    return -EEXIST;
  if (strlen(target) >= sizeof(tfs[0].target))
    return -ENAMETOOLONG;
  if (tfind(n) >= 0)
    return -EEXIST;
  int i = talloc();
  if (i < 0)
    return -ENOSPC;
  tfs[i].used = 1;
  tfs[i].is_dir = 0;
  tfs[i].is_symlink = 1;
  tfs[i].mode = 0120777;
  tfs[i].size = 0;
  tfs[i].cap = 0;
  tfs[i].data = 0;
  tfs[i].ino = next_tmp_ino++;
  strncpy(tfs[i].name, n, sizeof(tfs[i].name) - 1);
  tfs[i].name[sizeof(tfs[i].name) - 1] = 0;
  strcpy(tfs[i].target, target);
  return 0;
}

static int tmp_readlink_path(void *sb, const char *path, char *buf,
                             size_t bufsz) {
  (void)sb;
  if (!buf || bufsz == 0)
    return -EINVAL;
  int i = tfind(tname(path));
  if (i < 0)
    return -ENOENT;
  if (!tfs[i].is_symlink)
    return -EINVAL;
  size_t len = strlen(tfs[i].target);
  if (len > bufsz)
    len = bufsz;
  memcpy(buf, tfs[i].target, len);
  return (int)len;
}

static int tmp_mount(struct blkdev *d, void **sbp) {
  (void)d;
  *sbp = 0;
  return 0;
}

static int tmp_statfs(void *sb, struct kstatfs *out) {
  (void)sb;
  int used = 0;
  for (int i = 0; i < MAXT; i++)
    if (tfs[i].used)
      used++;
  out->type = 0x01021994;
  out->bsize = 4096;
  out->frsize = 4096;
  out->blocks = 1024;
  out->bfree = 1024;
  out->bavail = 1024;
  out->files = MAXT;
  out->ffree = MAXT - used;
  out->namelen = 255;
  return 0;
}

struct fs_ops tmp_fs = {
  .name = "tmpfs",
  .mount = tmp_mount,
  .open = tmp_open,
  .read = tmp_read,
  .write = tmp_write,
  .create = tmp_create,
  .readdir = tmp_readdir,
  .mkdir = tmp_mkdir,
  .rmdir = tmp_rmdir,
  .readlink = tmp_readlink_path,
  .symlink = tmp_symlink_path,
  .statfs = tmp_statfs
};
