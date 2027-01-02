#include <autoconf.h>
#include <drivers/blkdev.h>
#include <kernel/console.h>
#include <kernel/fs.h>
#include <kernel/proc.h>
#include <kernel/string.h>
#include <kernel/syscall.h>

#define MAX_MOUNTS 16
#ifndef AT_FDCWD
#define AT_FDCWD -100
#endif

static struct fs_ops *list[8];
static int cnt;
static struct mount_point mounts[MAX_MOUNTS];
static struct mount_point *root_mount = NULL;
static uint32_t next_dev_minor = 1;

extern struct fs_ops proc_fs, tmp_fs, dev_fs;
extern int proc_get_task_cwd(int pid, char *buf, size_t sz);
extern int proc_get_task_fd_path(int pid, int fd, char *buf, size_t sz);

#ifdef CONFIG_FS_EXT2
extern struct fs_ops ext2_fs;
#endif

#ifdef CONFIG_FS_EXT3
extern struct fs_ops ext3_fs;
#endif

#ifdef CONFIG_FS_EXT4
extern struct fs_ops ext4_fs;
#endif

#ifdef CONFIG_FS_FAT12
extern struct fs_ops fat12_fs;
#endif

#ifdef CONFIG_FS_FAT16
extern struct fs_ops fat16_fs;
#endif

#ifdef CONFIG_FS_FAT32
extern struct fs_ops fat32_fs;
#endif

void fs_register(struct fs_ops *o) {
  if (cnt < 8)
    list[cnt++] = o;
}

static int istmp(const char *p) {
  return p[0] == '/' && p[1] == 't' && p[2] == 'm' && p[3] == 'p' &&
         (p[4] == '/' || p[4] == 0);
}

static int isproc(const char *p) {
  return p[0] == '/' && p[1] == 'p' && p[2] == 'r' && p[3] == 'o' &&
         p[4] == 'c' && (p[5] == '/' || p[5] == 0);
}

void fs_init(void) {
  memset(mounts, 0, sizeof(mounts));
  void *dev_sb = NULL;
  if (dev_fs.mount(NULL, &dev_sb) == 0) {
    vfs_mount_at("/dev", &dev_fs, dev_sb);
  }
#ifdef CONFIG_FS_EXT4
  fs_register(&ext4_fs);
#endif

#ifdef CONFIG_FS_EXT3
  fs_register(&ext3_fs);
#endif

#ifdef CONFIG_FS_EXT2
  fs_register(&ext2_fs);
#endif

#ifdef CONFIG_FS_FAT32
  fs_register(&fat32_fs);
#endif

#ifdef CONFIG_FS_FAT16
  fs_register(&fat16_fs);
#endif

#ifdef CONFIG_FS_FAT12
  fs_register(&fat12_fs);
#endif
}

struct mount_point *find_mount(const char *path) {
  struct mount_point *best = NULL;
  int best_len = 0;

  for (int i = 0; i < MAX_MOUNTS; i++) {
    if (!mounts[i].in_use)
      continue;

    int mlen = strlen(mounts[i].path);
    if (strncmp(path, mounts[i].path, mlen) == 0) {
      if (path[mlen] == '/' || path[mlen] == '\0' || mlen == 1) {
        if (mlen > best_len) {
          best = &mounts[i];
          best_len = mlen;
        }
      }
    }
  }

  return best;
}

const char *get_relative_path(const char *path, struct mount_point *mp) {
  int mlen = strlen(mp->path);
  if (mlen == 1)
    return path;
  if (path[mlen] == '\0')
    return "/";
  return path + mlen;
}

int vfs_mount_at(const char *mount_path, struct fs_ops *ops, void *sb) {
  int slot = -1;
  for (int i = 0; i < MAX_MOUNTS; i++) {
    if (!mounts[i].in_use) {
      slot = i;
      break;
    }
  }
  if (slot < 0)
    return -1;

  strncpy(mounts[slot].path, mount_path, 255);
  mounts[slot].path[255] = '\0';
  mounts[slot].ops = ops;
  mounts[slot].sb = sb;
  mounts[slot].in_use = 1;
  mounts[slot].dev_minor = next_dev_minor++;

  if (strcmp(mount_path, "/") == 0) {
    root_mount = &mounts[slot];
  }

  return 0;
}

int vfs_umount(const char *mount_path) {
  for (int i = 0; i < MAX_MOUNTS; i++) {
    if (mounts[i].in_use && strcmp(mounts[i].path, mount_path) == 0) {
      mounts[i].in_use = 0;
      if (root_mount == &mounts[i])
        root_mount = NULL;
      return 0;
    }
  }
  return -1;
}

int vfs_get_mount(int idx, char *path, int path_sz, char *fsname,
                  int fsname_sz) {
  if (idx < 0 || idx >= MAX_MOUNTS)
    return -1;
  if (!mounts[idx].in_use)
    return -1;
  strncpy(path, mounts[idx].path, path_sz);
  path[path_sz - 1] = '\0';
  strncpy(fsname, mounts[idx].ops->name, fsname_sz);
  fsname[fsname_sz - 1] = '\0';
  return 0;
}

int vfs_mount(struct blkdev *d) {
  for (int i = 0; i < cnt; i++) {
    void *sb = NULL;
    if (list[i]->mount && list[i]->mount(d, &sb) == 0) {
      return vfs_mount_at("/", list[i], sb);
    }
  }
  return -1;
}

int fs_try_mount(struct blkdev *d, struct fs_ops **out_ops, void **out_sb) {
  for (int i = 0; i < cnt; i++) {
    void *sb = NULL;
    if (list[i]->mount && list[i]->mount(d, &sb) == 0) {
      *out_ops = list[i];
      *out_sb = sb;
      return 0;
    }
  }
  return -1;
}

const char *vfs_name(void) {
  return root_mount ? root_mount->ops->name : "none";
}


static int vfs_copy_path_out(const char *path, char *out, size_t outsz) {
  size_t len = strlen(path);
  if (!out || outsz == 0 || len >= outsz)
    return -ENAMETOOLONG;
  memcpy(out, path, len + 1);
  return 0;
}

static void vfs_parent_path(const char *cur, const char *root, size_t rootlen,
                            char *out, size_t outsz) {
  size_t len = strlen(cur);
  while (len > rootlen && cur[len - 1] == '/')
    len--;
  if (len <= rootlen) {
    if (rootlen >= outsz)
      rootlen = outsz - 1;
    memcpy(out, root, rootlen);
    out[rootlen] = 0;
    return;
  }
  while (len > rootlen && cur[len - 1] != '/')
    len--;
  if (len > rootlen)
    len--;
  if (len < rootlen)
    len = rootlen;
  if (len >= outsz)
    len = outsz - 1;
  memcpy(out, cur, len);
  out[len] = 0;
}

static int vfs_join_child(const char *cur, const char *name, size_t nlen,
                          char *out, size_t outsz) {
  size_t len = strlen(cur);
  if (len >= outsz)
    return -ENAMETOOLONG;
  memcpy(out, cur, len);
  if (len == 0 || out[len - 1] != '/') {
    if (len + 1 >= outsz)
      return -ENAMETOOLONG;
    out[len++] = '/';
  }
  if (len + nlen >= outsz)
    return -ENAMETOOLONG;
  memcpy(out + len, name, nlen);
  out[len + nlen] = 0;
  return 0;
}

int vfs_resolve_at(int dfd, const char *path, int flags, char *out,
                   size_t outsz) {
  if (!path || !path[0])
    return -ENOENT;
  if (!out || outsz == 0)
    return -ENAMETOOLONG;

  char cur[1024], rem[1024];
  const char *root = "/";
  size_t rootlen = 1;
  if (current && current->rootlen && current->root[0]) {
    root = current->root;
    rootlen = strlen(root);
    if (rootlen == 0 || rootlen >= sizeof(cur)) {
      root = "/";
      rootlen = 1;
    }
  }

  if (path[0] == '/') {
    memcpy(cur, root, rootlen);
    cur[rootlen] = 0;
  } else if (dfd == AT_FDCWD) {
    char cwd[256];
    cwd[0] = '/';
    cwd[1] = 0;
    if (current)
      proc_get_task_cwd(current->tgid, cwd, sizeof(cwd));
    if (strlen(cwd) >= sizeof(cur))
      return -ENAMETOOLONG;
    strcpy(cur, cwd);
  } else {
    char fdpath[128];
    fdpath[0] = 0;
    if (!current ||
        proc_get_task_fd_path(current->tgid, dfd, fdpath, sizeof(fdpath)) != 0)
      return -EBADF;
    if (fdpath[0] != '/')
      return -ENOTDIR;
    if (strlen(fdpath) >= sizeof(cur))
      return -ENAMETOOLONG;
    strcpy(cur, fdpath);
  }

  if (strlen(path) >= sizeof(rem))
    return -ENAMETOOLONG;
  strcpy(rem, path);

  int cur_is_dir = 1;
  if (path[0] != '/' && dfd != AT_FDCWD) {
    struct fs_file bf;
    int br = vfs_open_resolved(cur, &bf);
    if (br != 0)
      return br == -1 ? -ENOENT : br;
    cur_is_dir = ((bf.mode & 0170000) == 0040000);
    vfs_close(&bf);
  }

  int links = 0;
  for (;;) {
    const char *p = rem;
    while (*p == '/')
      p++;
    if (!*p) {
      if (!cur_is_dir)
        return -ENOTDIR;
      return vfs_copy_path_out(cur, out, outsz);
    }
    const char *start = p;
    while (*p && *p != '/')
      p++;
    size_t clen = (size_t)(p - start);
    if (clen > 255)
      return -ENAMETOOLONG;
    if (!cur_is_dir)
      return -ENOTDIR;

    if (clen == 1 && start[0] == '.') {
      size_t tail = strlen(p);
      memmove(rem, p, tail + 1);
      continue;
    }
    if (clen == 2 && start[0] == '.' && start[1] == '.') {
      char par[sizeof(cur)];
      vfs_parent_path(cur, root, rootlen, par, sizeof(par));
      strcpy(cur, par);
      cur_is_dir = 1;
      size_t tail = strlen(p);
      memmove(rem, p, tail + 1);
      continue;
    }

    char child[1024];
    int jr = vfs_join_child(cur, start, clen, child, sizeof(child));
    if (jr)
      return jr;
    const char *after = p;
    const char *q = after;
    while (*q == '/')
      q++;
    int is_last = (*q == '\0');
    int trailing = (*after == '/');

    struct fs_file f;
    int or = vfs_open_resolved(child, &f);
    if (or != 0) {
      if ((flags & VFS_ALLOW_MISSING) && is_last)
        return vfs_copy_path_out(child, out, outsz);
      return or == -1 ? -ENOENT : or;
    }
    uint32_t ft = f.mode & 0170000;
    vfs_close(&f);

    if (ft == 0120000) {
      if (is_last && !trailing && !(flags & VFS_FOLLOW))
        return vfs_copy_path_out(child, out, outsz);
      if (++links > 40)
        return -ELOOP;
      char tgt[1024];
      int n = vfs_readlink(child, tgt, sizeof(tgt) - 1);
      if (n < 0)
        return n == -1 ? -EINVAL : n;
      if ((size_t)n >= sizeof(tgt) - 1)
        return -ENAMETOOLONG;
      tgt[n] = 0;
      if (n == 0)
        return -ENOENT;
      char suffix[1024];
      size_t alen = strlen(after);
      if (alen >= sizeof(suffix))
        return -ENAMETOOLONG;
      memcpy(suffix, after, alen + 1);
      size_t tlen = (size_t)n;
      if (tlen + alen >= sizeof(rem))
        return -ENAMETOOLONG;
      if (tgt[0] == '/') {
        if (rootlen >= sizeof(cur))
          return -ENAMETOOLONG;
        memcpy(cur, root, rootlen);
        cur[rootlen] = 0;
        cur_is_dir = 1;
      }
      memcpy(rem, tgt, tlen);
      memcpy(rem + tlen, suffix, alen + 1);
      continue;
    }

    strcpy(cur, child);
    cur_is_dir = (ft == 0040000);
    if (is_last) {
      if (trailing && !cur_is_dir)
        return -ENOTDIR;
      return vfs_copy_path_out(cur, out, outsz);
    }
    size_t tail = strlen(after);
    memmove(rem, after, tail + 1);
  }
}

int vfs_open_resolved(const char *p, struct fs_file *f) {
  memset(f, 0, sizeof(*f));
  f->nlink = 0;
  if (istmp(p)) {
    f->ops = &tmp_fs;
    f->sb = 0;
    f->pos = 0;
    f->mode = 0040777;
    f->uid = 0;
    f->gid = 0;
    f->size = 4096;
    f->dev_major = 2;
    f->dev_minor = 0;
    f->ino = 1;

    if (strcmp(p, "/tmp") == 0 || strcmp(p, "/tmp/") == 0) {
      return 0;
    }
    return tmp_fs.open(0, p, f);
  }
  if (isproc(p)) {
    f->ops = &proc_fs;
    f->sb = 0;
    f->pos = 0;
    f->mode = 0040555;
    f->uid = 0;
    f->gid = 0;
    f->size = 4096;
    f->dev_major = 3;
    f->dev_minor = 0;
    f->ino = 1;

    if (strcmp(p, "/proc") == 0 || strcmp(p, "/proc/") == 0) {
      return 0;
    }
    return proc_fs.open(0, p, f);
  }

  struct mount_point *mp = find_mount(p);
  if (!mp)
    return -ENOENT;

  const char *rel_path = get_relative_path(p, mp);
  f->ops = mp->ops;
  f->sb = mp->sb;
  f->pos = 0;
  f->dev_major = 1;
  f->dev_minor = mp->dev_minor;

  if (strcmp(rel_path, "/") == 0 || strcmp(rel_path, "") == 0) {
    f->mode = 0040755;
    f->uid = 0;
    f->gid = 0;
    f->size = 4096;
    f->priv = NULL;
    mp->ops->open(mp->sb, rel_path, f);
    return 0;
  }

  int ret = mp->ops->open(mp->sb, rel_path, f);
  if (ret == 0) {
    if (f->mode == 0)
      f->mode = 0100644;
  }
  return ret;
}

int vfs_open(const char *p, struct fs_file *f) {
  char resolved[1024];
  int r = vfs_resolve_at(AT_FDCWD, p, VFS_FOLLOW, resolved,
                         sizeof(resolved));
  if (r)
    return r;
  return vfs_open_resolved(resolved, f);
}

int vfs_create(const char *p) {
  if (istmp(p))
    return tmp_fs.create(0, p);
  if (isproc(p))
    return -1;

  struct mount_point *mp = find_mount(p);
  if (!mp)
    return -ENOENT;
  if (!mp->ops->create)
    return -ENOSYS;

  const char *rel_path = get_relative_path(p, mp);
  return mp->ops->create(mp->sb, rel_path);
}

int64_t vfs_read(struct fs_file *f, void *out, size_t len) {
  if (!f->ops || !f->ops->read)
    return -1;
  if (!vfs_check_perm(f, 4))
    return -1;

  return f->ops->read(f, out, len);
}

int64_t vfs_write(struct fs_file *f, const void *in, size_t len) {
  if (!f || (f->mode & 0170000) == 0040000)
    return -EISDIR;
  if (!f->ops || !f->ops->write) {
    return -EPERM;
  }

  if (!vfs_check_perm(f, 2)) {
    return -EPERM;
  }

  int64_t ret = f->ops->write(f, in, len);
  if (ret < 0) {
  }

  return ret;
}

int vfs_truncate(struct fs_file *f, uint64_t length) {
    if (!f || !f->ops)
        return -EPERM;
    if (!vfs_check_perm(f, 2))
        return -EPERM;

    if (f->ops->truncate) {
        return f->ops->truncate(f, length);
    }
    f->size = length;
    return 0;
}

int vfs_readdir(const char *p, int i, struct fs_dirent *d) {
  if (istmp(p))
    return tmp_fs.readdir(0, p, i, d);
  if (isproc(p))
    return proc_fs.readdir(0, p, i, d);

  struct mount_point *mp = find_mount(p);
  if (!mp)
    return -1;

  const char *rel_path = get_relative_path(p, mp);
  int ret = mp->ops->readdir(mp->sb, rel_path, i, d);

  if (ret == 0) {
    if (d->mode == 0)
      d->mode = d->is_dir ? 0755 : 0644;
  }

  return ret;
}

int vfs_close(struct fs_file *f) {
  if (f->ops && f->ops->close) {
    f->ops->close(f);
  }
  return 0;
}

extern int tmp_unlink_path(const char *);
int vfs_unlink(const char *p) {
  if (istmp(p))
    return tmp_unlink_path(p);
  if (isproc(p))
    return -1;

  struct mount_point *mp = find_mount(p);
  if (!mp)
    return -ENOENT;
  if (!mp->ops->unlink)
    return -ENOSYS;

  const char *rel_path = get_relative_path(p, mp);
  return mp->ops->unlink(mp->sb, rel_path);
}

int vfs_mkdir(const char *p, uint32_t mode) {
  if (istmp(p))
    return tmp_fs.mkdir(0, p, mode);
  if (isproc(p))
    return -EROFS;

  struct mount_point *mp = find_mount(p);
  if (!mp)
    return -ENOENT;
  if (!mp->ops->mkdir)
    return -EROFS;

  const char *rel_path = get_relative_path(p, mp);
  return mp->ops->mkdir(mp->sb, rel_path, mode);
}

int vfs_rmdir(const char *p) {
  if (istmp(p))
    return tmp_fs.rmdir(0, p);
  if (isproc(p))
    return -1;

  struct mount_point *mp = find_mount(p);
  if (!mp)
    return -1;
  if (!mp->ops->rmdir)
    return -1;

  const char *rel_path = get_relative_path(p, mp);
  return mp->ops->rmdir(mp->sb, rel_path);
}

int vfs_readlink(const char *path, char *buf, size_t bufsz) {
  if (istmp(path)) {
    if (!tmp_fs.readlink)
      return -ENOSYS;
    return tmp_fs.readlink(0, path, buf, bufsz);
  }
  if (isproc(path)) {
    if (!proc_fs.readlink)
      return -ENOSYS;
    return proc_fs.readlink(0, path, buf, bufsz);
  }
  struct mount_point *mp = find_mount(path);
  if (!mp)
    return -ENOENT;
  if (!mp->ops->readlink)
    return -ENOSYS;

  const char *rel_path = get_relative_path(path, mp);
  return mp->ops->readlink(mp->sb, rel_path, buf, bufsz);
}

int vfs_symlink(const char *path, const char *target) {
  if (istmp(path)) {
    if (!tmp_fs.symlink)
      return -ENOSYS;
    return tmp_fs.symlink(0, path, target);
  }
  if (isproc(path))
    return -EROFS;

  struct mount_point *mp = find_mount(path);
  if (!mp)
    return -ENOENT;
  if (!mp->ops->symlink)
    return -ENOSYS;

  const char *rel_path = get_relative_path(path, mp);
  return mp->ops->symlink(mp->sb, rel_path, target);
}

int vfs_link(const char *oldpath, const char *newpath) {
  if (istmp(oldpath) || istmp(newpath)) {
    if (istmp(oldpath) != istmp(newpath))
      return -EXDEV;
    if (!tmp_fs.link)
      return -EOPNOTSUPP;
    return tmp_fs.link(0, oldpath, newpath);
  }
  if (isproc(oldpath) || isproc(newpath))
    return -EPERM;

  struct mount_point *omp = find_mount(oldpath);
  struct mount_point *nmp = find_mount(newpath);
  if (!omp || !nmp)
    return -ENOENT;
  if (omp != nmp)
    return -EXDEV;
  if (!omp->ops->link)
    return -EOPNOTSUPP;

  const char *old_rel = get_relative_path(oldpath, omp);
  const char *new_rel = get_relative_path(newpath, nmp);
  return omp->ops->link(omp->sb, old_rel, new_rel);
}

int vfs_fstatfs(struct fs_file *f, struct kstatfs *out) {
  if (!f || !f->ops || !out)
    return -EINVAL;
  memset(out, 0, sizeof(*out));
  if (!f->ops->statfs)
    return -EOPNOTSUPP;
  return f->ops->statfs(f->sb, out);
}

int vfs_statfs(const char *path, struct kstatfs *out) {
  struct fs_file f;
  int r = vfs_open(path, &f);
  if (r)
    return r;
  r = vfs_fstatfs(&f, out);
  vfs_close(&f);
  return r;
}

int vfs_check_perm(struct fs_file *f, int access_mode) {
  if (!f)
    return 0;
  if (!current || current->euid == 0)
    return 1;
  uint32_t mode = f->mode & 0777;
  if (!mode)
    return 1;
  uint32_t bits;
  if (current->euid == f->uid)
    bits = (mode >> 6) & 7;
  else if (current->egid == f->gid || current->gid == f->gid)
    bits = (mode >> 3) & 7;
  else
    bits = mode & 7;
  return (bits & (uint32_t)access_mode) == (uint32_t)access_mode;
}
