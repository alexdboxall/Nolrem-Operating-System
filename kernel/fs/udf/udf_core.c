/*
* udf_core.c - mounting a UDF volume
*
* The order of it:
*   1. Find an Anchor Volume Descriptor Pointer. It's at a fixed place (sector 256, or 256 sectors from the end, or the last
*      sector), so we try each, with each sector size that the disc could have.
*   2. It points to the Volume Descriptor Sequence, a list of descriptors in no particular order: we want the partitions
*      (Partition Descriptors) and the logical volume (Logical Volume Descriptor), taking the latest of any that are
*      in there more than once. If the main sequence is no good, there's a reserve copy.
*   3. The logical volume says how its partitions (as numbered in addresses) are made from the real ones (the partition
*      maps), and where the File Set Descriptor is, which says where the root directory is.
*/

#include <common.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <log.h>
#include <unaligned.h>
#include <stdbit.h>
#include <fs/udf/udf.h>
#include <fs/udf/udf_private.h>

const struct ro_fs_ops udf_fs_ops = {
    .name = "udf",
    .lookup = UdfLookup,
    .read_dir = UdfReadDir,
};

#define UDF_MAX_VDS_BLOCKS      256
#define UDF_MAX_LVD_BYTES       8192
#define UDF_MAX_SPARING_BYTES   (1024 * 1024)
#define UDF_MAX_VDP_JUMPS       4

struct udf_vds {
    uint32_t lvd_vdsn;
    uint64_t lvd_block;
    bool have_lvd;
    uint32_t pd_vdsn[UDF_MAX_PARTITIONS];
};

/* Lets go of what the partition maps hold, ready for another try at mounting. */
pageable static void UdfResetMaps(struct udf_vol* uv) {
    for (uint32_t i = 0; i < uv->map_count; ++i) {
        struct udf_map* map = &uv->maps[i];
        if (map->spares != NULL) {
            FreeHeap(map->spares);
        }
        if (map->vat != NULL) {
            RoNodeFree(map->vat);
        }
        if (map->meta != NULL) {
            RoNodeFree(map->meta);
        }
    }
    memset(uv->maps, 0, sizeof(uv->maps));
    uv->map_count = 0;
    uv->vat_block_valid = false;
}

pageable static void UdfFreeVolume(struct udf_vol* uv) {
    UdfResetMaps(uv);
    if (uv->vat_block != NULL) {
        FreeHeap(uv->vat_block);
    }
    KeDestroyStaticMutex(&uv->vat_lock);
    FreeHeap(uv);
}

/*
* Goes through a Volume Descriptor Sequence of 'blocks' blocks starting at 'start'. Fills in the partitions of the volume and says where the
* Logical Volume Descriptor is. Returns 0 if both were found.
*/
pageable static int UdfReadVds(struct udf_vol* uv, struct udf_vds* vds, uint32_t start, uint32_t blocks) {
    uint8_t* buffer = AllocHeap(uv->lb_size);
    if (buffer == NULL) {
        return ENOMEM;
    }

    int result = 0;
    uint32_t jumps = 0;

    for (uint32_t i = 0; i < blocks; ++i) {
        uint64_t block = (uint64_t) start + i;
        uint16_t ident;

        int status = UdfReadTagged(uv, block, (uint32_t) block, &ident, buffer);
        if (status == UDF_NO_TAG) {
            break;      /* what's after the end of the sequence is blank */
        }
        if (status != 0) {
            result = status;
            break;
        }

        uint32_t vdsn = ReadUnaligned32LE(buffer + 16);

        if (ident == UDF_TAG_TD) {
            break;

        } else if (ident == UDF_TAG_VDP) {
            /* "The sequence goes on over there". */
            uint32_t length = ReadUnaligned32LE(buffer + 20) & 0x3FFFFFFFu;
            uint32_t where = ReadUnaligned32LE(buffer + 24);
            if (++jumps > UDF_MAX_VDP_JUMPS || length < uv->lb_size) {
                break;
            }
            start = where;
            blocks = MIN(length >> uv->lb_shift, (uint32_t) UDF_MAX_VDS_BLOCKS);
            i = (uint32_t) -1;      /* (so the loop's increment makes it 0) */

        } else if (ident == UDF_TAG_PD) {
            uint16_t number = ReadUnaligned16LE(buffer + 22);
            uint32_t slot = UDF_MAX_PARTITIONS;
            for (uint32_t j = 0; j < UDF_MAX_PARTITIONS; ++j) {
                if (uv->partitions[j].valid && uv->partitions[j].number == number) {
                    slot = j;
                    break;
                }
            }
            if (slot == UDF_MAX_PARTITIONS) {
                for (uint32_t j = 0; j < UDF_MAX_PARTITIONS; ++j) {
                    if (!uv->partitions[j].valid) {
                        slot = j;
                        break;
                    }
                }
            } else if (vds->pd_vdsn[slot] > vdsn) {
                continue;
            }
            if (slot != UDF_MAX_PARTITIONS) {
                struct udf_partition* p = &uv->partitions[slot];
                p->valid = true;
                p->number = number;
                p->vdsn = vdsn;
                p->start = ReadUnaligned32LE(buffer + 188);
                p->length = ReadUnaligned32LE(buffer + 192);
                vds->pd_vdsn[slot] = vdsn;
            }

        } else if (ident == UDF_TAG_LVD) {
            if (!vds->have_lvd || vdsn > vds->lvd_vdsn) {
                vds->have_lvd = true;
                vds->lvd_vdsn = vdsn;
                vds->lvd_block = block;
            }
        }
    }

    FreeHeap(buffer);

    if (result == 0 && (!vds->have_lvd || !uv->partitions[0].valid)) {
        result = ENOTSUP;
    }
    return result;
}

/* A sparing table, from one of the places that a Sparable Partition Map says that they are. */
pageable static void UdfLoadSparing(struct udf_vol* uv, struct udf_map* map, const uint8_t* pm) {
    uint32_t tables = pm[42];
    uint32_t table_size = ReadUnaligned32LE(pm + 44);
    if (tables > 4 || table_size < 56 || table_size > UDF_MAX_SPARING_BYTES) {
        return;
    }

    uint8_t* table = AllocHeap(table_size);
    if (table == NULL) {
        return;
    }

    for (uint32_t i = 0; i < tables; ++i) {
        uint32_t where = ReadUnaligned32LE(pm + 48 + 4 * i);
        if (uv->blocks != 0 && where >= uv->blocks) {
            continue;
        }
        if (RoDiskReadBytes(&uv->ro, (uint64_t) where << uv->lb_shift, table, table_size) != 0) {
            continue;
        }
        if (memcmp(table + 17, "*UDF Sparing Table", 18) != 0) {
            continue;
        }

        uint32_t count = ReadUnaligned16LE(table + 48);
        count = MIN(count, (table_size - 56) / 8);

        map->spares = AllocHeap(count != 0 ? count * 8 : 8);
        if (map->spares == NULL) {
            break;
        }
        for (uint32_t j = 0; j < count; ++j) {
            map->spares[2 * j] = ReadUnaligned32LE(table + 56 + 8 * j);
            map->spares[2 * j + 1] = ReadUnaligned32LE(table + 56 + 8 * j + 4);
        }
        map->spare_count = count;
        break;
    }
    FreeHeap(table);
}

/* The partition maps of a Logical Volume Descriptor. */
pageable static int UdfReadMaps(struct udf_vol* uv, const uint8_t* lvd, uint32_t lvd_bytes) {
    uint32_t table_length = ReadUnaligned32LE(lvd + 264);
    uint32_t count = ReadUnaligned32LE(lvd + 268);
    if (count == 0 || count > UDF_MAX_MAPS || 440 + table_length > lvd_bytes) {
        return ENOTSUP;
    }

    uint32_t pos = 440;
    uint32_t end = 440 + table_length;

    for (uint32_t i = 0; i < count; ++i) {
        if (pos + 2 > end) {
            return ENOTSUP;
        }
        const uint8_t* pm = lvd + pos;
        uint32_t type = pm[0];
        uint32_t length = pm[1];
        if (length < 6 || pos + length > end) {
            return ENOTSUP;
        }

        struct udf_map* map = &uv->maps[i];
        memset(map, 0, sizeof(*map));
        uint16_t number;

        if (type == 1) {
            map->type = UDF_MAP_PHYSICAL;
            number = ReadUnaligned16LE(pm + 4);

        } else if (type == 2 && length >= 44) {
            number = ReadUnaligned16LE(pm + 38);
            const uint8_t* id = pm + 5;

            if (memcmp(id, "*UDF Virtual Partition", 22) == 0) {
                map->type = UDF_MAP_VIRTUAL;
            } else if (memcmp(id, "*UDF Sparable Partition", 23) == 0) {
                map->type = UDF_MAP_SPARABLE;
            } else if (memcmp(id, "*UDF Metadata Partition", 23) == 0) {
                map->type = UDF_MAP_METADATA;
            } else {
                return ENOTSUP;
            }
        } else {
            return ENOTSUP;
        }

        uint32_t slot = UDF_MAX_PARTITIONS;
        for (uint32_t j = 0; j < UDF_MAX_PARTITIONS; ++j) {
            if (uv->partitions[j].valid && uv->partitions[j].number == number) {
                slot = j;
                break;
            }
        }
        if (slot == UDF_MAX_PARTITIONS) {
            return ENOTSUP;
        }
        map->partition = (uint8_t) slot;

        if (map->type == UDF_MAP_SPARABLE) {
            map->packet_length = ReadUnaligned16LE(pm + 40);
            /* (the sparing tables are read when the map is in use, below, as they need the disc's block size) */
        }

        pos += length;
        uv->map_count = i + 1;
    }

    /* The maps that need something read (the first is put in its place as soon as it's known). */
    pos = 440;
    for (uint32_t i = 0; i < uv->map_count; ++i) {
        const uint8_t* pm = lvd + pos;
        struct udf_map* map = &uv->maps[i];
        pos += pm[1];

        if (map->type == UDF_MAP_SPARABLE) {
            UdfLoadSparing(uv, map, pm);

        } else if (map->type == UDF_MAP_VIRTUAL) {
            int status = UdfLoadVat(uv, i);
            if (status != 0) {
                KeLogPrintf("[udf]: couldn't find the virtual allocation table\n");
                return status;
            }

        } else if (map->type == UDF_MAP_METADATA) {
            int status = UdfLoadMetadata(uv, i, ReadUnaligned32LE(pm + 40), ReadUnaligned32LE(pm + 44));
            if (status != 0) {
                KeLogPrintf("[udf]: couldn't read the metadata file\n");
                return status;
            }
        }
    }
    return 0;
}

/* The anchor, with the sector size that is being tried: where the volume descriptor sequences are. */
pageable static bool UdfFindAnchor(struct udf_vol* uv, uint32_t extents[2][2]) {
    uint8_t* buffer = AllocHeap(uv->lb_size);
    if (buffer == NULL) {
        return false;
    }

    uint64_t candidates[3];
    uint32_t candidate_count = 0;
    candidates[candidate_count++] = 256;
    if (uv->blocks > 257) {
        candidates[candidate_count++] = uv->blocks - 257;
    }
    if (uv->blocks > 1) {
        candidates[candidate_count++] = uv->blocks - 1;
    }

    bool found = false;
    for (uint32_t i = 0; i < candidate_count && !found; ++i) {
        uint16_t ident;
        if (UdfReadTagged(uv, candidates[i], (uint32_t) candidates[i], &ident, buffer) != 0 || ident != UDF_TAG_AVDP) {
            continue;
        }

        /* The main sequence's length and location, and then the reserve one's. */
        for (int e = 0; e < 2; ++e) {
            uint32_t length = ReadUnaligned32LE(buffer + 16 + 8 * e) & 0x3FFFFFFFu;
            extents[e][0] = ReadUnaligned32LE(buffer + 20 + 8 * e);
            extents[e][1] = MIN(length >> uv->lb_shift, (uint32_t) UDF_MAX_VDS_BLOCKS);
        }
        found = true;
    }

    FreeHeap(buffer);
    return found;
}

/* Reads the File Set Descriptor, which has the root's address. */
pageable static int UdfFindRoot(struct udf_vol* uv, const uint8_t* lvd, uint16_t* partref, uint32_t* lbn) {
    uint32_t fsd_length = ReadUnaligned32LE(lvd + 248) & 0x3FFFFFFFu;
    uint32_t fsd_lbn = ReadUnaligned32LE(lvd + 252);
    uint16_t fsd_partref = ReadUnaligned16LE(lvd + 256);

    uint8_t* buffer = AllocHeap(uv->lb_size);
    if (buffer == NULL) {
        return ENOMEM;
    }

    /* There can be several File Set Descriptors (a few versions of the file set), we take the first. */
    uint32_t blocks = MAX(1u, MIN(fsd_length >> uv->lb_shift, 16u));
    int result = ENOENT;

    for (uint32_t i = 0; i < blocks; ++i) {
        uint64_t block;
        int status = UdfMapBlock(uv, fsd_partref, fsd_lbn + i, &block);
        if (status != 0) {
            result = status;
            break;
        }

        uint16_t ident;
        status = UdfReadTagged(uv, block, UDF_ANY_LOCATION, &ident, buffer);
        if (status != 0 && status != UDF_NO_TAG) {
            result = status;
            break;
        }
        if (status == UDF_NO_TAG || ident == UDF_TAG_TD) {
            break;
        }
        if (ident != UDF_TAG_FSD) {
            continue;
        }

        *lbn = ReadUnaligned32LE(buffer + 404);
        *partref = ReadUnaligned16LE(buffer + 408);
        result = 0;
        break;
    }

    FreeHeap(buffer);
    return result;
}

/* Tries a mount with the logical block size set in the volume. */
pageable static int UdfTryMount(struct udf_vol* uv, struct file** out) {
    uint32_t extents[2][2];
    if (!UdfFindAnchor(uv, extents)) {
        return ENOTSUP;
    }

    struct udf_vds vds;
    int status = ENOTSUP;

    /* The reserve sequence is for if the main one is damaged. */
    for (int e = 0; e < 2; ++e) {
        memset(uv->partitions, 0, sizeof(uv->partitions));
        memset(&vds, 0, sizeof(vds));
        if (extents[e][1] == 0) {
            continue;
        }
        status = UdfReadVds(uv, &vds, extents[e][0], extents[e][1]);
        if (status == 0) {
            break;
        }
    }
    if (status != 0) {
        return status;
    }

    /* The Logical Volume Descriptor is more than a block (when they're small) if it has many maps. */
    uint8_t* lvd = AllocHeap(UDF_MAX_LVD_BYTES);
    if (lvd == NULL) {
        return ENOMEM;
    }
    memset(lvd, 0, UDF_MAX_LVD_BYTES);

    uint64_t lvd_byte = vds.lvd_block << uv->lb_shift;
    uint64_t lvd_bytes = MIN((uint64_t) UDF_MAX_LVD_BYTES, uv->ro.disk_bytes - lvd_byte);

    status = RoDiskReadBytes(&uv->ro, lvd_byte, lvd, (size_t) lvd_bytes);
    if (status == 0 && (!UdfTagValid(lvd, UDF_ANY_LOCATION, NULL) || ReadUnaligned32LE(lvd + 212) != uv->lb_size)) {
        status = ENOTSUP;
    }
    if (status == 0) {
        status = UdfReadMaps(uv, lvd, (uint32_t) lvd_bytes);
    }

    uint16_t root_partref = 0;
    uint32_t root_lbn = 0;
    if (status == 0) {
        status = UdfFindRoot(uv, lvd, &root_partref, &root_lbn);
    }

    if (status == 0) {
        /* The volume's name: a dstring is in a field of a fixed size, with its length in the last byte. */
        uint32_t label_length = lvd[84 + 127];
        if (label_length > 1 && label_length < 128) {
            if (UdfDecodeCS0(lvd + 84, label_length, uv->label, sizeof(uv->label)) != 0) {
                uv->label[0] = '\0';
            }
        }
    }
    FreeHeap(lvd);
    if (status != 0) {
        return status;
    }

    uint64_t root_block;
    status = UdfMapBlock(uv, root_partref, root_lbn, &root_block);
    if (status != 0) {
        return status;
    }
    if (root_block > 0xFFFFFFFFu) {
        return EOVERFLOW;
    }

    struct ro_node* root;
    struct stat st;
    status = UdfBuildNode(uv, root_partref, root_lbn, (uint32_t) root_block, &root, &st);
    if (status != 0) {
        return status;
    }
    if (root->kind != RO_DIR) {
        RoNodeFree(root);
        return ENOTDIR;
    }

    status = RoMount(&uv->ro, root, st, out);
    if (status != 0) {
        return status;
    }

    static const char* const kinds[] = { "", "physical", "virtual", "sparable", "metadata" };
    KeLogPrintf("[udf]: \"%s\", %d byte blocks, %s partition\n", uv->label, (int) uv->lb_size, kinds[uv->maps[root_partref].type]);
    return 0;
}

pageable int UdfMountCreator(struct file* raw_device, struct file** out) {
    struct udf_vol* uv = AllocHeap(sizeof(struct udf_vol));
    if (uv == NULL) {
        return ENOMEM;
    }
    memset(uv, 0, sizeof(*uv));

    int status = RoVolInit(&uv->ro, raw_device, &udf_fs_ops, uv);
    if (status != 0) {
        FreeHeap(uv);
        return status;
    }
    KeInitStaticMutex(&uv->vat_lock);

    /*
    * The sector size isn't written anywhere that you can read it without knowing it. It is the size of the disc's blocks
    * (2048 for CDs and DVDs, 512 or 4096 for hard disks), and if it's the file of a disc on something else, 2048.
    */
    uint32_t sizes[4] = { uv->ro.dev_block, 2048, 512, 4096 };
    status = ENOTSUP;

    for (int i = 0; i < 4 && status == ENOTSUP; ++i) {
        bool repeated = false;
        for (int j = 0; j < i; ++j) {
            if (sizes[j] == sizes[i]) {
                repeated = true;
            }
        }
        if (repeated || sizes[i] < uv->ro.dev_block) {
            continue;       /* (a block can't be part of one of the device's) */
        }

        uv->lb_size = sizes[i];
        uv->lb_shift = (uint8_t) stdc_trailing_zeros(sizes[i]);
        uv->blocks = uv->ro.disk_bytes >> uv->lb_shift;

        if (uv->vat_block != NULL) {
            FreeHeap(uv->vat_block);
        }
        uv->vat_block = AllocHeap(uv->lb_size);
        if (uv->vat_block == NULL) {
            status = ENOMEM;
            break;
        }

        UdfResetMaps(uv);
        status = UdfTryMount(uv, out);
    }

    if (status != 0) {
        UdfFreeVolume(uv);
    }
    return status;
}

pageable void UdfInit(void) {
    int res = KeRegisterFilesystem("udf", UdfMountCreator);
    if (res != 0) {
        KeLogPrintf("[udf]: couldn't register the filesystem (error %d)\n", res);
    }
}
