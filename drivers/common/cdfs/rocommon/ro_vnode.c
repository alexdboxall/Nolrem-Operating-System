/*
* ro_vnode.c - the VFS side of the read only filesystems, the volume thread, and mounting
*/

#include <common.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <heap.h>
#include <log.h>
#include <assert.h>
#include <dirent.h>
#include <aio.h>
#include <vfs.h>
#include <thread.h>
#include <vmm.h>
#include <scheduler.h>
#include <msgbox.h>
#include <divmod.h>
#include <rocommon/ro_common.h>

#define RO_QUEUE_DEPTH 16

/* One thread per mounted volume, and its stack is that of a kernel thread: keep what's on it small. */
#define RO_THREAD_STACK 8192

/*
* ---------------------------------------------------------------------------
* The volume's thread
* ---------------------------------------------------------------------------
*/

int RoHandleRequest(const struct ro_request* req) {
    struct ro_node* node = req->node;

    if (node->kind == RO_DIR) {
        return node->vol->ops->read_dir(node, &req->aio->transfer);
    }
    if (node->kind == RO_SPECIAL) {
        return EINVAL;
    }
    return RoNodeRead(node, &req->aio->transfer);
}

indirect static void RoThread(void* context) {
    KeBeginNewThread();

    struct ro_vol* vol = context;

    while (true) {
        struct ro_request req;
        if (KeGetMessage(vol->msgbox, &req, TIMEOUT_INFINITE) != 0) {
            continue;
        }
        bool serving = KeBeginServingIO(req.aio);       /* (see AIO_FLAG_ON_CRITICAL_PAGING_PATH) */
        int status = RoHandleRequest(&req);
        KeEndServingIO(serving);
        KeSignalDoneIO(req.aio, status);
    }
}

/*
* ---------------------------------------------------------------------------
* Vnode operations
* ---------------------------------------------------------------------------
*/

indirect static int RoVnodeCheckOpen(struct vnode* vnode, int flags) {
    struct ro_node* node = vnode->data;
    int access = flags & O_ACCMODE;

    if (access == O_WRONLY || access == O_RDWR) {
        return node->kind == RO_DIR ? EISDIR : EROFS;
    }
    return 0;
}

indirect static int RoVnodeRead(struct aio* aio) {
    assert(aio->operation == AIO_OP_READ);

    struct vnode* vnode = aio->node;
    struct ro_node* node = vnode->data;

    /*
    * Reading the disk waits, which only the volume's thread is for. (The aio keeps the vnode, and so the node,
    * alive until the thread signals it.)
    */
    struct ro_request req = { .aio = aio, .node = node };
    return KePostMessage(node->vol->msgbox, (const void*) &req, TIMEOUT_DISK_OPERATION);
}

indirect static int RoVnodeWrite(struct aio*) {
    return EROFS;
}

indirect static int RoVnodeTruncate(struct aio*) {
    return EROFS;
}

indirect static int RoVnodeCreate(struct vnode*, struct vnode**, const char*, int, mode_t) {
    return EROFS;
}

indirect static int RoVnodeUnlink(struct vnode*) {
    return EROFS;
}

indirect static int RoVnodeCleanup(struct vnode* vnode) {
    RoNodeFree(vnode->data);
    vnode->data = NULL;
    return 0;
}

static int RoVnodeFollow(struct vnode* vnode, struct vnode** out, const char* name);

static const struct vnode_operations ro_vnode_ops = {
    .check_open     = RoVnodeCheckOpen,
    .read           = RoVnodeRead,
    .write          = RoVnodeWrite,
    .truncate       = RoVnodeTruncate,
    .create         = RoVnodeCreate,
    .follow         = RoVnodeFollow,
    .unlink         = RoVnodeUnlink,
    .cleanup        = RoVnodeCleanup,
};

/*
* Makes the vnode for something found in a directory. This takes the node (it is freed if this fails).
*/
static int RoCreateChildVnode(struct vnode* parent, struct ro_lookup* found, struct vnode** out) {
    struct ro_node* node = found->node;

    found->st.st_dev = parent->stat.st_dev;

    struct vnode* child = KeCreateVnode(ro_vnode_ops, found->st);
    if (child == NULL) {
        RoNodeFree(node);
        return ENOMEM;
    }
    child->data = node;     /* from here the vnode owns the node (see RoVnodeCleanup) */

    if (node->kind == RO_DIR) {
        node->parent = parent;
        KeRefObject(parent);
    }

    int status = KeRegisterNewVnode(child);
    if (status == EEXIST) {
        /*
        * Someone else opened the same thing while we were reading it. Share theirs, and throw ours away
        * (which also gives back the node, and the reference to the parent).
        */
        KeDerefObject(child);
        struct vnode* existing = KeTryFindAndReferenceExistingVnode(found->st.st_ino, parent->stat.st_dev);
        if (existing == NULL) {
            return EAGAIN;      /* it went away again in the meantime; the caller can retry */
        }
        *out = existing;
        return 0;
    }
    if (status != 0) {
        KeDerefObject(child);
        return status;
    }

    *out = child;
    return 0;
}

indirect static int RoVnodeFollow(struct vnode* vnode, struct vnode** out, const char* name) {
    struct ro_node* dir = vnode->data;
    if (dir->kind != RO_DIR) {
        return ENOTDIR;
    }

    if (!strcmp(name, ".")) {
        KeRefObject(vnode);
        *out = vnode;
        return 0;
    }
    if (!strcmp(name, "..")) {
        /* The root is its own parent. */
        struct vnode* parent = dir->parent != NULL ? dir->parent : vnode;
        KeRefObject(parent);
        *out = parent;
        return 0;
    }
    if (name[0] == '\0' || strlen(name) > RO_NAME_MAX) {
        return ENOENT;
    }

    struct ro_lookup found;
    memset(&found, 0, sizeof(found));

    int status = dir->vol->ops->lookup(dir, name, &found);
    if (status != 0) {
        return status;
    }

    if (found.existing != NULL) {
        *out = found.existing;
        return 0;
    }
    return RoCreateChildVnode(vnode, &found, out);
}

/*
* ---------------------------------------------------------------------------
* Mounting
* ---------------------------------------------------------------------------
*/

pageable int RoMount(struct ro_vol* vol, struct ro_node* root, struct stat root_st, struct file** out) {
    root_st.st_dev = vol->dev;

    struct vnode* vnode = KeCreateVnode(ro_vnode_ops, root_st);
    if (vnode == NULL) {
        RoNodeFree(root);
        return ENOMEM;
    }
    vnode->data = root;     /* from here the vnode owns it */

    struct file* file = KeCreateFile(vnode, 0, 0, true, false);
    if (file == NULL) {
        KeDerefObject(vnode);
        return ENOMEM;
    }

    /*
    * Last, as a thread can't be stopped again.
    */
    vol->msgbox = KeCreateMessageBox(sizeof(struct ro_request), RO_QUEUE_DEPTH);
    if (vol->msgbox == NULL) {
        KeDerefObject(file);
        KeDerefObject(vnode);
        return ENOMEM;
    }

    if (KeCreateThreadEx(KeGetKernelVas(), RoThread, vol, RO_THREAD_STACK) == NULL) {
        /* Without the thread nothing queued would ever be handled, and every waiter would hang. */
        KeDerefObject(vol->msgbox);
        vol->msgbox = NULL;
        KeDerefObject(file);
        KeDerefObject(vnode);
        return ENOMEM;
    }

    KeDerefObject(vnode);   /* the file keeps the vnode alive; this was only the creator's reference */
    *out = file;
    return 0;
}

/*
* ---------------------------------------------------------------------------
* Directory entries
* ---------------------------------------------------------------------------
*/

int RoReadDirEntryNumber(const struct transfer* io, uint64_t* index) {
    /* (sizeof(struct dirent) is a constant: this is a 64-bit offset divided by something that fits in 32 bits, see KeUDivMod64By32.) */
    uint32_t within;
    *index = KeUDivMod64By32(io->offset, sizeof(struct dirent), &within);
    return within == 0 ? 0 : EINVAL;
}

int RoTransferDirEntry(struct ro_vol* vol, struct transfer* io, uint32_t ino, uint8_t type, const char* name) {
    struct dirent dir;
    memset(&dir, 0, sizeof(dir));

    size_t length = strlen(name);
    if (length > RO_DIRENT_NAME_MAX) {
        return ENAMETOOLONG;        /* (the callers don't list names like this, so it doesn't get here) */
    }
    memcpy(dir.d_name, name, length);
    dir.d_name[length] = '\0';
    dir.d_namlen = (uint8_t) length;
    dir.d_ino = ino;
    dir.d_disk = (size_t) vol->dev;
    dir.d_type = type;

    return KePerformTransfer(&dir, io, sizeof(struct dirent));
}

bool RoDoDotEntries(struct ro_node* dir, struct transfer* io, uint64_t index, int* status) {
    if (index == 0) {
        *status = RoTransferDirEntry(dir->vol, io, dir->ino, DT_DIR, ".");
        return true;
    }
    if (index == 1) {
        uint32_t parent_ino = dir->parent != NULL ? (uint32_t) dir->parent->stat.st_ino : dir->ino;
        *status = RoTransferDirEntry(dir->vol, io, parent_ino, DT_DIR, "..");
        return true;
    }
    return false;
}
