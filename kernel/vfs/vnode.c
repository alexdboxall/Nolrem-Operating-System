#include <common.h>
#include <vnode.h>
#include <heap.h>
#include <errno.h>
#include <log.h>
#include <dirent.h>
#include <aio.h>
#include <sys/ioctl.h>

export struct vnode* KeCreateVnode(struct vnode_operations ops, struct stat st) {
    struct vnode* node = AllocHeap(sizeof(struct vnode));
    if (node == NULL) {
        return NULL;
    }
    KeInitObject(node, OBJ_VNODE);
    node->data = NULL;
    node->stat = st;
    node->flags = 0;
    node->ops = ops;
    return node;
}

indirect static void KeCleanupVnode(void* _node) {
    struct vnode* node = _node;
    if (node == NULL) {
        return;
    }
    if (node->stat.st_nlink == 0 && node->ops.delete != NULL) {
        node->ops.delete(node);
    }
    if (node->ops.cleanup != NULL) {
        node->ops.cleanup(node);
    }
    FreeHeap(node);
}

pageable void KeInitVnode(void) {
    KeRegisterObjectType(OBJ_VNODE, KeCleanupVnode);
}

static void KeCheckVnode(struct vnode* node) {
    (void) node;
    return;
}

int VnodeCheckOpen(struct vnode* node, int flags) {
    KeCheckVnode(node);
    if (node->ops.check_open == NULL) {
        return 0;
    }
    return node->ops.check_open(node, flags);
}

indirect int VnodeRead(struct aio* aio) {
    struct vnode* node = aio->node;
    struct transfer* io = &aio->transfer;
    KeCheckVnode(node);
    if (node->ops.read == NULL) {
        return ENOTSUP;
    }
    if (io->direction != TRANSFER_READ) {
        return EINVAL;
    }
    return node->ops.read(aio);
}

indirect int VnodeWrite(struct aio* aio) {
    struct vnode* node = aio->node;
    struct transfer* io = &aio->transfer;
    KeCheckVnode(node);
    if (node->ops.write == NULL) {
        return ENOTSUP;
    }
    if (io->direction != TRANSFER_WRITE) {
        return EINVAL;
    }
    return node->ops.write(aio);
}

int VnodeTruncate(struct aio* aio) {
    struct vnode* node = aio->node;
    KeCheckVnode(node);

    if (node->ops.truncate == NULL) {
        return ENOTSUP;
    }
    return node->ops.truncate(aio);
}

pageable int VnodeIoctl(struct vnode* node, int command, void* buffer) {
    KeCheckVnode(node);
    if (node->ops.ioctl == NULL) {
        if (command == TCGETS || command == TCSETS || command == TCSETSW || command == TCSETSF ||
            command == TIOCGPGRP || command == TIOCSPGRP) {
            return ENOTTY;
        }
        return ENOTSUP;
    }
    return node->ops.ioctl(node, command, buffer);
}

int VnodeCreate(struct vnode* node, struct vnode** out, const char* name, int flags, mode_t mode) {
    KeCheckVnode(node);
    if (node->ops.create == NULL) {
        return ENOTSUP;
    }
    return node->ops.create(node, out, name, flags, mode);
}

int VnodeFollow(struct vnode* node, struct vnode** new_node, const char* name) {
    KeCheckVnode(node);
    if (node->ops.follow == NULL) {
        return ENOTSUP;
    }
    return node->ops.follow(node, new_node, name);
}

uint8_t VnodeDirentType(struct vnode* node) {
    return IFTODT(node->stat.st_mode);
}

int VnodeUnlink(struct vnode* node) {
    KeCheckVnode(node);
    if (node->ops.unlink == NULL) {
        return ENOTSUP;
    }
    return node->ops.unlink(node);
}

int VnodeDelete(struct vnode* node) {
    KeCheckVnode(node);
    if (node->ops.delete == NULL) {
        return ENOTSUP;
    }
    return node->ops.delete(node);
}