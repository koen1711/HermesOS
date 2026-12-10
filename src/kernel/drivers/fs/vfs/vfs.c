#include "vfs.h"
#include "drivers/terminal/terminal.h"
#include "utils/str/str.h"
#include <drivers/fs/notify/inotify.h>
#include <drivers/fs/vfs/poll_head.h>
#include <drivers/syscalls/fd.h>
#include <drivers/net/socket/socket_file.h>
#include <hardware/smp/smp.h>
#include <utils/sync/spinlock.h>
#include <os/errno.h>


static struct file_s* fd_table[MAX_OPEN_FILES];
static spinlock_t fd_table_lock = { .name = "fd_table" };
static struct registered_driver_s driver_table[MAX_DRIVERS];
static struct mounted_file_system_s mount_table[MAX_MOUNTED_FILESYSTEMS];

static int driver_count = 0;

static void notify_file(const struct file_s* f, const uint32_t mask)
{
    if (f->filename[0] != '\0' && inotify_active())
        inotify_notify(f->filename, mask, f->node->type == INODE_DIR);
}

static struct registered_driver_s* get_driver(const char* fs_name)
{
    for (int i = 0; i < driver_count; i++)
    {
        if ((strcmp((driver_table[i].name), fs_name) == nullptr))
        {
            return &driver_table[i];
        }
    }
    return nullptr;
}

static struct mounted_file_system_s* find_mount(const char* path, const char** rest)
{
    struct mounted_file_system_s* best = nullptr;
    size_t best_len = 0;

    for (int i = 0; i < MAX_MOUNTED_FILESYSTEMS; i++)
    {
        if (mount_table[i].root == nullptr) continue;

        const size_t len = mount_table[i].mount_path_length;
        if (strncmp(path, mount_table[i].mount_path, len) != 0) { continue; }

        const char next = path[len];
        if (next != '\0' && next != '/' && len != 1) { continue; }

        if (best == nullptr || len > best_len)
        {
            best = &mount_table[i];
            best_len = len;
        }
    }
    if (best != nullptr) 
        *rest = path + best_len;
    
    return best;
}

int vfs_register_driver(const char* name, file_system_driver_t* fsd)
{
    if (name == nullptr || fsd == nullptr)
        return -1;
    if (driver_count >= MAX_DRIVERS) 
        return -1;
    
    for (int i = 0; i < driver_count; i++)
    {
        if (strcmp(name, driver_table[i].name) == 0) 
            return -1;
    }
    strncpy(driver_table[driver_count].name, name, VFS_NAME_MAX - 1);
    driver_table[driver_count].fsd = fsd;
    driver_count++;
    return 0;
}


int vfs_mount(const char* mount_path, const char* fs_name, void* blob)
{
    registered_driver_t* reg_driver = get_driver(fs_name);
    if (reg_driver == nullptr) 
        return -1;

    for (int i = 0; i < MAX_MOUNTED_FILESYSTEMS; i++)
    {
        if (mount_table[i].root != nullptr &&
            strcmp(mount_path, mount_table[i].mount_path) == 0) 
            return -1;
    }

    struct inode_s* root_node = reg_driver->fsd->mount(blob);
    if (root_node == nullptr) 
        return -1;

    for (int i = 0; i < MAX_MOUNTED_FILESYSTEMS; i++)
    {
        if (mount_table[i].root == nullptr)
        {
            mount_table[i].driver = reg_driver;
            mount_table[i].root = root_node;
            strncpy(mount_table[i].mount_path, mount_path, VFS_PATH_MAX - 1);
            mount_table[i].mount_path_length = strlen(mount_table[i].mount_path);
            return 0;
        }
    }
    reg_driver->fsd->unmount(root_node);
    return -1;
}

int vfs_unmount(const char* mount_path)
{
    for (int i = 0; i < MAX_MOUNTED_FILESYSTEMS; i++)
    {
        if (mount_table[i].root != nullptr && strcmp(mount_path, mount_table[i].mount_path) == 0)
        {
            if (mount_table[i].open_count > 0)
                return -1;
            mount_table[i].driver->fsd->unmount(mount_table[i].root);
            memset(&mount_table[i], 0, sizeof(mount_table[i]));
            return 0;
        }
    }
    return -1;
}

static void release_node(const mounted_file_system_t* mount, struct inode_s* node)
{
    if (node == nullptr || node == mount->root)
        return;
    if (node->iops != nullptr && node->iops->release != nullptr)
        node->iops->release(node);
}

static struct file_s* get_file(const int fd)
{
    if (fd < 0 || fd >= MAX_OPEN_FILES) 
        return nullptr;
    
    return fd_table[fd];
}

struct file_s* vfs_get_file(const int fd)
{
    return get_file(fd);
}

int vfs_install(struct file_s* f)
{
    uint64_t flags;
    spinlock_acquire_irqsave(&fd_table_lock, &flags);
    for (int i = 0; i < MAX_OPEN_FILES; i++)
    {
        if (fd_table[i] == nullptr)
        {
            f->id = i;
            fd_table[i] = f;
            spinlock_release_irqrestore(&fd_table_lock, flags);
            return i;
        }
    }
    spinlock_release_irqrestore(&fd_table_lock, flags);
    return -1;
}

void vfs_uninstall(struct file_s* f)
{
    uint64_t flags;
    spinlock_acquire_irqsave(&fd_table_lock, &flags);
    if (fd_table[f->id] == f)
        fd_table[f->id] = nullptr;
    spinlock_release_irqrestore(&fd_table_lock, flags);
}


static int vfs_walk(const char* path, mounted_file_system_t** mount_out, struct inode_s** out)
{
    const char* rest;
    mounted_file_system_t* mount = find_mount(path, &rest);
    if (mount == nullptr)
        return -ENOENT;
    struct inode_s* current = mount->root;
    while (*rest != '\0')
    {
        while (*rest == '/') rest++;
        if (*rest == '\0') { break; }
        size_t n = 0;
        while (rest[n] != '/' && rest[n] != '\0') n++;

        char name[MAX_FILE_PATH];
        if (n >= sizeof(name) || current->iops == nullptr || current->iops->lookup == nullptr)
        {
            const int err = n >= sizeof(name) ? -ENAMETOOLONG : -ENOTDIR;
            release_node(mount, current);
            return err;
        }
        memcpy(name, rest, n);
        name[n] = '\0';

        struct inode_s* next = current->iops->lookup(current, name);
        release_node(mount, current);
        current = next;
        if (current == nullptr)
            return -ENOENT;

        rest += n;
    }
    *mount_out = mount;
    *out = current;
    return 0;
}

int vfs_open(const char* path, const int flags)
{
    mounted_file_system_t* mount;
    struct inode_s* current;
    const int err = vfs_walk(path, &mount, &current);
    if (err)
        return err;
    if (current->fops == nullptr || current->fops->open == nullptr)
    {
        release_node(mount, current);
        return -EACCES;
    }

    struct file_s* f = malloc(sizeof(struct file_s));
    if (f == nullptr)
    {
        release_node(mount, current);
        return -ENOMEM;
    }
    memset(f, 0, offsetof(struct file_s, filename));

    f->node = current;
    f->flags = flags;
    f->file_position = 0;
    f->mount = mount;
    f->ref_count = 1;

    strncpy(f->filename, path, sizeof(f->filename) - 1);
    f->filename[sizeof(f->filename) - 1] = '\0';

    if (current->fops->open(current, f) < 0)
    {
        release_node(mount, current);
        free(f);
        return -EACCES;
    }
    if (vfs_install(f) >= 0)
    {
        mount->open_count++;
        notify_file(f, IN_OPEN);
        return (int)f->id;
    }

    if (current->fops->close) current->fops->close(f);
    release_node(mount, current);
    free(f);
    return -ENFILE;
}

ssize_t vfs_read(const int fd, void* buf, const size_t length)
{
    struct file_s* f = get_file(fd);
    if (f == nullptr) 
        return -EBADF;

    if (!(f->flags & O_RDONLY)) 
        return -EBADF;

    if (f->node->type == INODE_DIR)
        return -EISDIR;
    if (f->node->fops == nullptr || f->node->fops->read == nullptr) 
        return -EINVAL;

    const ssize_t n = f->node->fops->read(f, buf, length);
    if (n > 0)
        notify_file(f, IN_ACCESS);
    return n;
}

ssize_t vfs_write(const int fd, const void* buf, const size_t length)
{
    struct file_s* f = get_file(fd);
    if (f == nullptr) 
        return -EBADF;

    if (!(f->flags & O_WRONLY)) 
        return -EBADF;

    if (f->node->type == INODE_DIR)
        return -EISDIR;
    if (f->node->fops == nullptr || f->node->fops->write == nullptr)
        return -EROFS;
    const ssize_t n = f->node->fops->write(f, buf, length);
    if (n > 0)
        notify_file(f, IN_MODIFY);
    return n;
}

// The directory holding path and the last component of path, which points into path
static int vfs_parent(const char* path, mounted_file_system_t** mount, struct inode_s** dir, const char** name)
{
    const char* slash = nullptr;
    for (const char* p = path; *p; p++)
        if (*p == '/') slash = p;
    if (slash == nullptr || slash[1] == '\0')
        return -EBUSY;

    char parent[VFS_PATH_MAX];
    const size_t len = slash == path ? 1 : (size_t)(slash - path);
    if (len >= sizeof(parent))
        return -ENAMETOOLONG;
    memcpy(parent, path, len);
    parent[len] = '\0';

    const int err = vfs_walk(parent, mount, dir);
    if (err)
        return err;
    if ((*dir)->type != INODE_DIR)
    {
        release_node(*mount, *dir);
        return -ENOTDIR;
    }
    *name = slash + 1;
    return 0;
}

int vfs_create(const char* path, const bool directory)
{
    mounted_file_system_t* mount;
    struct inode_s* dir;
    const char* name;
    int err = vfs_parent(path, &mount, &dir, &name);
    if (err)
        return err;
    err = dir->iops && dir->iops->create ? dir->iops->create(dir, name, directory) : -EROFS;
    release_node(mount, dir);
    if (err == 0)
        inotify_notify(path, IN_CREATE, directory);
    return err;
}

int vfs_unlink(const char* path, const bool directory)
{
    mounted_file_system_t* mount;
    struct inode_s* dir;
    const char* name;
    int err = vfs_parent(path, &mount, &dir, &name);
    if (err)
        return err;
    err = dir->iops && dir->iops->unlink ? dir->iops->unlink(dir, name, directory) : -EROFS;
    release_node(mount, dir);
    if (err == 0)
        inotify_deleted(path, directory);
    return err;
}

int vfs_rename(const char* old_path, const char* new_path, const bool no_replace)
{
    const size_t old_len = strlen(old_path);
    if (strncmp(new_path, old_path, old_len) == 0 && new_path[old_len] == '/')
        return -EINVAL;

    size_t old_type = INODE_FILE;
    if (inotify_active())
        vfs_path_type(old_path, &old_type);

    mounted_file_system_t* old_mount;
    mounted_file_system_t* new_mount;
    struct inode_s* old_dir;
    struct inode_s* new_dir;
    const char* old_name;
    const char* new_name;
    int err = vfs_parent(old_path, &old_mount, &old_dir, &old_name);
    if (err)
        return err;
    if ((err = vfs_parent(new_path, &new_mount, &new_dir, &new_name)) != 0)
    {
        release_node(old_mount, old_dir);
        return err;
    }
    if (old_mount != new_mount)
        err = -EXDEV;
    else if (!old_dir->iops || !old_dir->iops->rename)
        err = -EROFS;
    else
        err = old_dir->iops->rename(old_dir, old_name, new_dir, new_name, no_replace);
    release_node(new_mount, new_dir);
    release_node(old_mount, old_dir);
    if (err == 0)
        inotify_moved(old_path, new_path, old_type == INODE_DIR);
    return err;
}

int vfs_path_type(const char* path, size_t* type)
{
    mounted_file_system_t* mount;
    struct inode_s* node;
    const int err = vfs_walk(path, &mount, &node);
    if (err)
        return err;
    *type = node->type;
    release_node(mount, node);
    return 0;
}

int vfs_truncate(const int fd, const size_t size)
{
    struct file_s* f = get_file(fd);
    if (f == nullptr)
        return -EBADF;
    if (f->node->type == INODE_DIR)
        return -EISDIR;
    if (f->node->fops == nullptr || f->node->fops->truncate == nullptr)
        return -EINVAL;
    const int err = f->node->fops->truncate(f, size);
    if (err == 0)
        notify_file(f, IN_MODIFY);
    return err;
}

int64_t vfs_seek(const int fd, const int64_t offset, const enum seek_origin origin)
{
    struct file_s* f = get_file(fd);
    if (f == nullptr) 
        return -EBADF;
    if (f->node->type != INODE_FILE && f->node->type != INODE_DIR)
        return -ESPIPE;

    int64_t base;
    switch (origin)
    {
        case SEEK_SET:
            base = 0;
            break;
        case SEEK_CUR:
            base = (int64_t)f->file_position;
            break;
        case SEEK_END:
            base = (int64_t)f->node->size;
            break;
        default:
            return -EINVAL;
    }
    if (offset < 0 && base + offset < 0)
        return -EINVAL;

    if (f->node->type == INODE_DIR && (origin != SEEK_SET || offset != 0))
        return -EINVAL;

    f->file_position = (size_t)(base + offset);
    return (int64_t)f->file_position;
}

int vfs_readdir(const int fd, struct vfs_dirent* out)
{
    struct file_s* f = get_file(fd);
    if (f == nullptr)
        return -EBADF;
    if (f->node->type != INODE_DIR)
        return -ENOTDIR;
    if (f->node->fops == nullptr || f->node->fops->readdir == nullptr)
        return -EINVAL;
    return f->node->fops->readdir(f, out);
}


static uint32_t inode_perm(const inode_t* node)
{
    if (node->has_attrs)
        return node->mode;
    switch (node->type) {
    case INODE_SOCKET:
        return 0777;
    case INODE_PIPE:
        return 0600;
    case INODE_CHAR:
        return 0666;
    default:
        return 0755;
    }
}

int vfs_setattr(const struct file_s* f, const struct vfs_attr* attr)
{
    inode_t* node = f->node;
    struct vfs_attr next = *attr;
    next.valid &= ~VFS_ATTR_KILL_SUID;
    if (!(attr->valid & VFS_ATTR_MODE))
        next.mode = inode_perm(node);
    if (!(attr->valid & VFS_ATTR_UID))
        next.uid = node->uid;
    if (!(attr->valid & VFS_ATTR_GID))
        next.gid = node->gid;
    if ((attr->valid & VFS_ATTR_KILL_SUID) && node->type != INODE_DIR) {
        uint32_t mode = next.mode & ~04000u;
        if (mode & 0010)
            mode &= ~02000u;
        if (mode != next.mode) {
            next.mode = mode;
            next.valid |= VFS_ATTR_MODE;
        }
    }
    if (next.valid == 0)
        return 0;

    const inode_operations_t* ops = node->iops;
    if (ops != nullptr && ops->setattr != nullptr) {
        const int err = ops->setattr(node, &next);
        if (err)
            return err;
    }
    if (next.valid & (VFS_ATTR_MODE | VFS_ATTR_UID | VFS_ATTR_GID)) {
        node->mode = next.mode;
        node->uid = next.uid;
        node->gid = next.gid;
        node->has_attrs = true;
    }
    if (next.valid & VFS_ATTR_MTIME)
        node->mtime = (uint64_t)next.mtime;
    notify_file(f, IN_ATTRIB);
    return 0;
}

int vfs_stat(const int fd, vfs_stat_t* st)
{
    const struct file_s* f = get_file(fd);
    if (f == nullptr || st == nullptr)
        return -1;

    st->size = f->node->size;
    st->type = f->node->type;
    st->ino = f->node->id;
    st->mtime = f->node->mtime;
    st->perm = inode_perm(f->node);
    st->uid = f->node->uid;
    st->gid = f->node->gid;
    return 0;
}

int vfs_statfs(const struct file_s* f, struct vfs_statfs* out)
{
    if (f == nullptr || out == nullptr)
        return -EBADF;
    const struct mounted_file_system_s* m = f->mount;
    if (m == nullptr || m->driver->fsd->statfs == nullptr)
        return -ENOSYS;
    return m->driver->fsd->statfs(m->root, out);
}

ssize_t vfs_getxattr(const struct file_s* f, const char* name, void* value, const size_t size)
{
    const inode_operations_t* ops = f->node->iops;
    if (ops == nullptr || ops->getxattr == nullptr)
        return -EOPNOTSUPP;
    return ops->getxattr(f->node, name, value, size);
}

int vfs_setxattr(const struct file_s* f, const char* name, const void* value, const size_t size, const int flags)
{
    const inode_operations_t* ops = f->node->iops;
    if (ops == nullptr || ops->setxattr == nullptr)
        return -EOPNOTSUPP;
    const int err = ops->setxattr(f->node, name, value, size, flags);
    if (err == 0)
        notify_file(f, IN_ATTRIB);
    return err;
}

ssize_t vfs_listxattr(const struct file_s* f, char* list, const size_t size)
{
    const inode_operations_t* ops = f->node->iops;
    if (ops == nullptr || ops->listxattr == nullptr)
        return 0;
    return ops->listxattr(f->node, list, size);
}

int vfs_removexattr(const struct file_s* f, const char* name)
{
    const inode_operations_t* ops = f->node->iops;
    if (ops == nullptr || ops->removexattr == nullptr)
        return -EOPNOTSUPP;
    return ops->removexattr(f->node, name);
}

int vfs_normalize_path(const char* base, const char* path, char* out)
{
    size_t len = 0;
    out[len++] = '/';

    for (int pass = path[0] == '/' ? 1 : 0; pass < 2; pass++)
    {
        const char* p = pass == 0 ? base : path;
        while (*p != '\0')
        {
            while (*p == '/') p++;
            if (*p == '\0') break;
            size_t n = 0;
            while (p[n] != '/' && p[n] != '\0') n++;

            if (n == 2 && p[0] == '.' && p[1] == '.') {
                while (len > 1 && out[len - 1] != '/') len--;
                if (len > 1) len--;
            } else if (n != 1 || p[0] != '.') {
                if (len + (len > 1) + n >= VFS_PATH_MAX)
                    return -ENAMETOOLONG;
                if (len > 1) out[len++] = '/';
                memcpy(out + len, p, n);
                len += n;
            }
            p += n;
        }
    }
    out[len] = '\0';
    return 0;
}

const char* vfs_strip_root(const char* root, const char* path)
{
    const size_t len = strlen(root);
    if (len <= 1)
        return path;
    if (strncmp(path, root, len) != 0 || (path[len] != '/' && path[len] != '\0'))
        return nullptr;
    return path[len] ? path + len : "/";
}

int vfs_resolve_root(const char* root, const char* base, const char* path, char* out)
{
    const char* user_base = vfs_strip_root(root, base);
    char user[VFS_PATH_MAX];
    const int err = vfs_normalize_path(user_base ? user_base : "/", path, user);
    if (err)
        return err;
    const size_t len = strlen(root);
    if (len <= 1) {
        memcpy(out, user, strlen(user) + 1);
        return 0;
    }
    const size_t user_len = user[1] ? strlen(user) : 0;
    if (len + user_len >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    memcpy(out, root, len);
    memcpy(out + len, user, user_len);
    out[len + user_len] = '\0';
    return 0;
}

void vfs_file_release(struct file_s* f)
{
#ifdef HERMES_NET_UNLOCKED_CTL
    const bool locked = !(f->mount == nullptr && f->node->fops == &socket_fops) && kernel_lock_enter();
#else
    const bool locked = kernel_lock_enter();
#endif
    const size_t id = f->id;
    epoll_file_release(f);
    if (f->node->fops != nullptr && f->node->fops->close != nullptr)
        f->node->fops->close(f);
    if (f->mount != nullptr)
    {
        notify_file(f, f->flags & O_WRONLY ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE);
        release_node(f->mount, f->node);
        f->mount->open_count--;
    }
    fd_pin_quiesce();
    free(f);
    uint64_t flags;
    spinlock_acquire_irqsave(&fd_table_lock, &flags);
    fd_table[id] = nullptr;
    spinlock_release_irqrestore(&fd_table_lock, flags);
    if (locked)
        kernel_lock_exit();
}

void vfs_file_put(struct file_s* f)
{
    if (__atomic_sub_fetch(&f->ref_count, 1, __ATOMIC_ACQ_REL) == 0)
        vfs_file_release(f);
}

int vfs_close(const int fd)
{
    struct file_s* f = get_file(fd);

    if (f == nullptr) 
        return -1;
    vfs_file_put(f);
    return 0;
}

int vfs_sync()
{
    int err = 0;
    for (int i = 0; i < MAX_MOUNTED_FILESYSTEMS; i++)
    {
        const mounted_file_system_t* m = &mount_table[i];
        if (m->root != nullptr && m->driver->fsd->sync != nullptr && m->driver->fsd->sync(m->root) < 0)
            err = -EIO;
    }
    return err;
}

int vfs_fallocate(int fd, int mode, int64_t offset, int64_t len)
{
    struct file_s* f = get_file(fd);
    if (f == nullptr)
        return -EBADF;
    if (f->node->type != INODE_FILE)
        return -EINVAL;
    if (f->node->fops == nullptr || f->node->fops->fallocate == nullptr)
        return -EOPNOTSUPP;
    const int err = f->node->fops->fallocate(f, mode, offset, len);
    if (err == 0)
        notify_file(f, IN_MODIFY);
    return err;
}