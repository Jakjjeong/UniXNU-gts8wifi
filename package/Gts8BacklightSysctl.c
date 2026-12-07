// SPDX-License-Identifier: BSD-2-Clause-Patent
// kern.gts8_bright: the panel's brightness in percent (Gts8Backlight.cpp). Read it with `sysctl kern.gts8_bright`; a root shell sets
// it with `sudo sysctl kern.gts8_bright=40`. -1 while the backlight is not running (gts8-bl=0 or 2, or no usable DSI link). Writes
// go through the same clamp as every other level (never dark, never above the boot loader's level).
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <kern/locks.h>

// One SPMI observer read at a time, for every reader in the kernel. The channels are per APID but the answers are not independent: with
// Gts8Keys.cpp polling the PON beside Gts8UsbHost.cpp's ADC, the PON reads returned the ADC's register values (v140: 0x18, 0x02, 0x01).
LCK_GRP_DECLARE(gts8_spmi_group, "gts8-spmi");
LCK_MTX_DECLARE(gts8_spmi_mutex, &gts8_spmi_group);
void gts8_spmi_lock(void);
void gts8_spmi_unlock(void);
void gts8_spmi_lock(void) {lck_mtx_lock(&gts8_spmi_mutex);}
void gts8_spmi_unlock(void) {lck_mtx_unlock(&gts8_spmi_mutex);}

extern int gts8_backlight_get_percent(void);
extern int gts8_backlight_set_percent(int percent);

// Gts8Backlight.cpp calls this, so the archive member that carries the sysctl is linked with it.
int gts8_backlight_sysctl_anchor(void);
int gts8_backlight_sysctl_anchor(void) {return 0;}

static int gts8_bright_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  int value = gts8_backlight_get_percent(), changed = 0;
  const int error = sysctl_io_number(req, value, sizeof value, &value, &changed);
  if (error || !changed) return error;
  if (value < 0 || value > 100) return EINVAL;
  return gts8_backlight_set_percent(value) ? ENODEV : 0;
}
SYSCTL_PROC(_kern, OID_AUTO, gts8_bright, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, gts8_bright_sysctl, "I",
            "Galaxy Tab S8 panel brightness in percent, 0..100 (0 is the dim floor, never dark)");
