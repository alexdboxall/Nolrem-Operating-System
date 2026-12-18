/*
* iso_core.c - mounting an ISO 9660 volume
*
* The volume descriptors start at sector 16 (of 2048 bytes, whatever the block size is) and go on until a
* terminator. We want the primary one (type 1), which has the root directory, and a supplementary
* one (type 2) if it's for Joliet, which has the same files with other names.
*/

#include <common.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <log.h>
#include <stdbit.h>
#include <unaligned.h>
#include <fs/iso9660/iso9660.h>
#include <fs/iso9660/iso_private.h>

const struct ro_fs_ops iso_fs_ops = {
    .name = "iso9660",
    .lookup = IsoLookup,
    .read_dir = IsoReadDir,
};

static bool IsoIsJolietDescriptor(const uint8_t* vd) {
    /* The escape sequences say that the names are UCS-2, at level 1, 2 or 3. */
    return vd[88] == '%' && vd[89] == '/' && (vd[90] == '@' || vd[90] == 'C' || vd[90] == 'E');
}

static bool IsoValidBlockSize(uint32_t size) {
    return size >= 512 && size <= RO_MAX_DEV_BLOCK && (size & (size - 1)) == 0;
}

/*
* Reads the first record of the root directory (its "."), which is where Rock Ridge says that it's there.
*/
static bool IsoRootHasRockRidge(struct iso_vol* iv, const struct iso_rec* root, uint8_t* skip) {
    uint8_t bytes[ISO_REC_MAX];
    uint64_t where = ((uint64_t) root->lba + root->ear_length) << iv->lb_shift;

    if (RoDiskReadBytes(&iv->ro, where, bytes, ISO_REC_MIN) != 0) {
        return false;
    }
    if (bytes[0] > ISO_REC_MIN && RoDiskReadBytes(&iv->ro, where, bytes, bytes[0]) != 0) {
        return false;
    }

    struct iso_rec dot;
    if (IsoParseRecord(bytes, bytes[0], &dot) != 0) {
        return false;
    }
    return IsoDetectRockRidge(iv, &dot, skip);
}

pageable int IsoMountCreator(struct file* raw_device, struct file** out) {
    struct iso_vol* iv = AllocHeap(sizeof(struct iso_vol));
    if (iv == NULL) {
        return ENOMEM;
    }
    memset(iv, 0, sizeof(*iv));

    int status = RoVolInit(&iv->ro, raw_device, &iso_fs_ops, iv);
    if (status != 0) {
        FreeHeap(iv);
        return status;
    }

    uint8_t* vd = AllocHeap(ISO_SECTOR);
    if (vd == NULL) {
        FreeHeap(iv);
        return ENOMEM;
    }

    bool have_primary = false;
    bool have_joliet = false;
    uint8_t primary_root[ISO_REC_MIN];
    uint8_t joliet_root[ISO_REC_MIN];
    uint32_t primary_block_size = 0;
    uint32_t joliet_block_size = 0;
    uint64_t primary_blocks = 0;

    for (int i = 0; i < ISO_MAX_VDS; ++i) {
        status = RoDiskReadBytes(&iv->ro, (uint64_t) (ISO_FIRST_VD_SECTOR + i) * ISO_SECTOR, vd, ISO_SECTOR);
        if (status != 0 || memcmp(vd + 1, "CD001", 5) != 0 || vd[6] != 1) {
            break;      /* not a volume descriptor, so this isn't ISO 9660 (or it is the end of them) */
        }

        uint8_t type = vd[0];
        if (type == 255) {
            break;
        }

        if (type == 1 && !have_primary) {
            have_primary = true;
            primary_block_size = ReadUnaligned16LE(vd + 128);
            primary_blocks = ReadUnaligned32LE(vd + 80);
            memcpy(primary_root, vd + 156, ISO_REC_MIN);

            /* The label is d-characters, padded with spaces. */
            memcpy(iv->label, vd + 40, 32);
            iv->label[32] = '\0';
            for (int j = 31; j >= 0 && iv->label[j] == ' '; --j) {
                iv->label[j] = '\0';
            }

        } else if (type == 2 && !have_joliet && IsoIsJolietDescriptor(vd)) {
            have_joliet = true;
            joliet_block_size = ReadUnaligned16LE(vd + 128);
            memcpy(joliet_root, vd + 156, ISO_REC_MIN);
        }
    }
    FreeHeap(vd);

    if (!have_primary || !IsoValidBlockSize(primary_block_size)) {
        FreeHeap(iv);
        return ENOTSUP;
    }

    iv->lb_size = primary_block_size;
    iv->lb_shift = (uint8_t) stdc_trailing_zeros(primary_block_size);
    iv->volume_blocks = primary_blocks;

    struct iso_rec root;
    if (IsoParseRecord(primary_root, ISO_REC_MIN, &root) != 0 || !(root.flags & ISO_FLAG_DIR)) {
        FreeHeap(iv);
        return ENOTSUP;
    }

    /*
    * Which names? Rock Ridge if it's there (as it has the permissions and everything), then Joliet,
    * and if not then the plain ones.
    */
    const char* kind = "plain";
    if (IsoRootHasRockRidge(iv, &root, &iv->su_skip)) {
        iv->rock_ridge = true;
        kind = "Rock Ridge";

    } else if (have_joliet && IsoValidBlockSize(joliet_block_size)) {
        struct iso_rec joliet;
        if (IsoParseRecord(joliet_root, ISO_REC_MIN, &joliet) == 0 && (joliet.flags & ISO_FLAG_DIR)) {
            iv->joliet = true;
            iv->lb_size = joliet_block_size;
            iv->lb_shift = (uint8_t) stdc_trailing_zeros(joliet_block_size);
            root = joliet;
            kind = "Joliet";
        }
    }

    struct ro_node* root_node = RoNodeCreate(&iv->ro, RO_DIR, 1);
    if (root_node == NULL) {
        FreeHeap(iv);
        return ENOMEM;
    }
    status = RoNodeAddExtent(root_node, ((uint64_t) root.lba + root.ear_length) << iv->lb_shift, root.size);
    root_node->size = root.size;
    if (status != 0) {
        RoNodeFree(root_node);
        FreeHeap(iv);
        return status;
    }

    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_ino = 1;
    st.st_mode = S_IFDIR | 0555;
    st.st_nlink = 1;
    st.st_size = RoClampSize(root.size);
    st.st_blksize = iv->lb_size;
    st.st_mtime = IsoParseDate7(root.raw + 18);
    st.st_atime = st.st_mtime;
    st.st_ctime = st.st_mtime;

    status = RoMount(&iv->ro, root_node, st, out);
    if (status != 0) {
        FreeHeap(iv);
        return status;
    }

    KeLogPrintf("[iso9660]: \"%s\", %s names, %d byte blocks\n", iv->label, kind, (int) iv->lb_size);
    return 0;
}

pageable void IsoInit(void) {
    int res = KeRegisterFilesystem("iso9660", IsoMountCreator);
    if (res != 0) {
        KeLogPrintf("[iso9660]: couldn't register the filesystem (error %d)\n", res);
    }
}
