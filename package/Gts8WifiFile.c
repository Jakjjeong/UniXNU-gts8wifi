/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Galaxy Tab S8 Wi-Fi firmware from a file of the running system (gts8-wifi, package/Gts8WifiProbe.cpp): the second place the probe looks
 * when the boot payload's addon has no gts8-firmware/wifi/<name> entry. The directory is GTS8_WIFI_FIRMWARE_DIR on the Data volume,
 * filled by hand from the tablet's own vendor firmware (never part of this repository). Compiled with the kernel's C flags. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include <IOKit/IOLib.h>

#define GTS8_WIFI_FIRMWARE_DIR "/private/var/db/gts8-wifi"

/* Third place: a raw table in the unused part of userdata's end reserve (ShengUfs log-reserve, 1024 MiB: the log is the last 32 MiB
 * and its export region the 256 MiB below; this table starts 512 MiB before the end). Written from TWRP by
 * scripts/host/pack-raw-firmware.py. Block 0: "GTS8FW01", u32 count, then count entries of { char name[32]; u64 offset; u64 size }
 * (offset in bytes from the table's start). */
extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
#define GTS8_RAW_FW_BLOCKS_FROM_END 131072ULL
struct gts8_raw_fw_entry { char name[32]; uint64_t offset, size; };
static int gts8_wifi_raw_read(const char *name, uint8_t **data, size_t *size)
{
    uint32_t lun = 0; uint64_t first = 0, blocks = 0;
    if (!native_ufs_part_find || !native_ufs_part_read || !native_ufs_part_find("userdata", &lun, &first, &blocks) ||
        blocks <= GTS8_RAW_FW_BLOCKS_FROM_END) return ENOENT;
    const uint64_t base = first + blocks - GTS8_RAW_FW_BLOCKS_FROM_END;
    uint8_t *head = IOMallocData(4096);
    if (!head) return ENOMEM;
    int error = ENOENT;
    if (native_ufs_part_read(lun, base, 1, head) && memcmp(head, "GTS8FW01", 8) == 0) {
        uint32_t count; memcpy(&count, head + 8, 4);
        for (uint32_t i = 0; i < count && 16 + (i + 1) * sizeof(struct gts8_raw_fw_entry) <= 4096; ++i) {
            struct gts8_raw_fw_entry e; memcpy(&e, head + 16 + i * sizeof(e), sizeof(e));
            e.name[31] = 0;
            if (strcmp(e.name, name) != 0) continue;
            if (!e.size || e.size > 16u * 1024 * 1024 || (e.offset % 4096) || e.offset / 4096 + (e.size + 4095) / 4096 > GTS8_RAW_FW_BLOCKS_FROM_END) {
                error = EFBIG; break;
            }
            const size_t span = (size_t)((e.size + 4095) & ~4095ULL);
            uint8_t *buffer = IOMallocData(span);
            if (!buffer) { error = ENOMEM; break; }
            if (!native_ufs_part_read(lun, base + e.offset / 4096, (uint32_t)(span / 4096), buffer)) { IOFreeData(buffer, span); error = EIO; break; }
            /* Hand back exactly size bytes in an allocation of that size. */
            uint8_t *exact = IOMallocData((size_t)e.size);
            if (!exact) { IOFreeData(buffer, span); error = ENOMEM; break; }
            memcpy(exact, buffer, (size_t)e.size);
            IOFreeData(buffer, span);
            *data = exact; *size = (size_t)e.size;
            error = 0;
            break;
        }
    }
    IOFreeData(head, 4096);
    return error;
}

/* Reads GTS8_WIFI_FIRMWARE_DIR/<name> (a plain name, at most 16 MiB) into IOMallocData memory the caller owns. 0, or an errno. */
int gts8_wifi_file_read(const char *name, uint8_t **data, size_t *size)
{
    *data = NULL; *size = 0;
    if (!name || !*name || strchr(name, '/') || strlen(name) > 64) return EINVAL;
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", GTS8_WIFI_FIRMWARE_DIR, name);
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULL;
    int error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    uint8_t *buffer = NULL;
    size_t length = 0;
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_data_size);
        error = vnode_getattr(vp, &va, ctx);
        if (!error && (vnode_vtype(vp) != VREG || !va.va_data_size || va.va_data_size > 16u * 1024 * 1024)) error = EFBIG;
        if (!error) {
            length = (size_t)va.va_data_size;
            buffer = IOMallocData(length);
            if (!buffer) error = ENOMEM;
            else {
                int resid = 0;
                error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, (int)length, 0, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
                                vfs_context_proc(ctx));
                if (!error && resid) error = EIO;
            }
        }
        vnode_close(vp, FREAD, ctx);
    }
    if (error) {
        if (buffer) IOFreeData(buffer, length);
        return gts8_wifi_raw_read(name, data, size) == 0 ? 0 : error;
    }
    *data = buffer;
    *size = length;
    return 0;
}
