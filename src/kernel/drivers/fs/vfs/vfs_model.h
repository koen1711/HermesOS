#ifndef DRIVERS_FS_VFS_VFS_MODEL_H
#define DRIVERS_FS_VFS_VFS_MODEL_H

#include <os/stdbool.h>

// generic: socket I/O takes the same VFS syscall path as every other file. direct: socket syscalls go straight from
// the pinned fd to the socket layer.
static inline bool vfs_direct_sockets()
{
#ifdef HERMES_VFS_GENERIC
    return false;
#else
    return true;
#endif
}

#endif //DRIVERS_FS_VFS_VFS_MODEL_H
