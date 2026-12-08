/* What the ath11k sources use beyond the ath12k shim. */
#ifndef LX_ATH11K_H
#define LX_ATH11K_H
struct ath11k_base; struct ath11k; struct ath11k_pci;
typedef unsigned long kernel_ulong_t;
#define swab32(x) __builtin_bswap32(x)
#define prefetch(p) __builtin_prefetch(p)
static inline void *memset32(u32 *p, u32 v, size_t n) { for (size_t i = 0; i < n; i++) p[i] = v; return p; }
/* the window is mapped uncached or kept in step by lx_dma_sync: one kind of device memory */
#define dma_alloc_noncoherent(d, n, h, dir, f) lx_dma_alloc(d, n, h)
#define dma_free_noncoherent(d, n, p, h, dir) lx_dma_free(d, n, p, h)
#define devm_ioremap(d, pa, n) lx_ioremap(pa, n)
#define resource_size(r) ((r)->end - (r)->start + 1)
#define of_reserved_mem_region_to_resource(n, i, r) (-ENODEV)
#define of_property_present(n, p) 0
#define of_machine_is_compatible(c) 0
#define of_find_node_by_type(f, t) ((struct device_node *)0)
#define unregister_pm_notifier(n) 0
#define PM_HIBERNATION_PREPARE 1
#define PM_POST_HIBERNATION 2
#define PM_SUSPEND_PREPARE 3
#define PM_POST_SUSPEND 4
#define PM_RESTORE_PREPARE 5
#define PM_POST_RESTORE 6
/* no DMI tables on this board: no quirk matches */
enum { DMI_NONE, DMI_BOARD_VENDOR, DMI_PRODUCT_NAME };
struct dmi_strmatch { int slot; const char *substr; };
struct dmi_system_id { const char *ident; struct dmi_strmatch matches[4]; void *driver_data; };
#define DMI_MATCH(s, t) { s, t }
#define dmi_first_match(t) ((const struct dmi_system_id *)0)
/* the board's address, when the firmware gives none (src/nw_wifi.c) */
void nw_board_mac(u8 *a);
#define device_get_mac_address(d, a) (nw_board_mac(a), 0)
#endif
