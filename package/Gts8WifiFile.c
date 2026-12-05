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
        return error;
    }
    *data = buffer;
    *size = length;
    return 0;
}
