/*
 * CDFS.SYS: the filesystem drivers for optical discs. ISO 9660 (with Rock Ridge and Joliet) and UDF 1.02 to 2.60,
 * both read only, both built on the code that they share (rocommon).
 *
 * InitDriver() is the entry point: it is the only thing that the kernel needs to find (it is the only symbol
 * that is exported, and it is also the ELF entry point). All it does is register the two filesystems with
 * KeRegisterFilesystem(), after which they are tried on anything that is mounted. Nothing here runs a thread
 * or holds on to anything that would have to be given back, so there is nothing to undo.
 *
 * Filesystems are tried most recently registered first, so ISO 9660 is registered before UDF: a disc that has
 * both (most DVDs: UDF, with an ISO 9660 "bridge" for old systems) is mounted as UDF, like Windows does.
 */

#include <common.h>
#include <iso9660/iso9660.h>
#include <udf/udf.h>
#include <driver_includeonce.h>

indirect export pageable void InitDriver(void) {
    IsoInit();
    UdfInit();
}
