/* SPDX-License-Identifier: GPL-2.0-only */
/* Galaxy Tab S8 (SM-X700) Bluetooth: QcaBluetooth's Linux adapter (src/qbt_linux.c of UniXNU/QcaBluetooth, compiled here in place
 * of the component's own object, so its static helpers set_speed() and startup_owner are shared) with a start for this board's
 * QCA6490, a WCN6855-family controller. The component's qbt_boot() is sheng's (QCA_WCN7850: hmtbtfw/hmtnv names, then
 * qca_set_bdaddr); gts8_qbt_boot() runs the same Linux sequence as QCA_WCN6855 (btqca.c: qca/wcnhpbtfw<rom>.tlv, falling back to
 * qca/hpbtfw<rom>.tlv; qca/wcnhpnv<rom>.bin, falling back to qca/hpnv<rom>[g].bin), then an explicit HCI Reset and Read BD_ADDR,
 * and logs every step (milestone M0: no host stack yet). */
#define qbt_boot gts8_qbt_boot_wcn7850
#include "qbt_linux.c"
#undef qbt_boot
#include "Gts8QbtBoot.h"

int gts8_qbt_boot(struct qbt *q, uint32_t speed, struct gts8_qbt_report *r)
{
    memset(r, 0, sizeof(*r));
    uint8_t baud;
    switch (speed) {
    case 115200: baud = QCA_BAUDRATE_115200; break;
    case 3000000: baud = QCA_BAUDRATE_3000000; break;
    case 3200000: baud = QCA_BAUDRATE_3200000; break;
    default: return r->error = -EINVAL;
    }
    struct qbt *expected = NULL;
    if (!__atomic_compare_exchange_n(&startup_owner, &expected, q, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return r->error = -EBUSY;
    struct qbt_platform platform = q->ops; struct qbt_stats stats = q->stats;
    memset(q, 0, sizeof(*q)); q->ops = platform; q->stats = stats; q->stats.tlv_sent = q->stats.tlv_acks = 0;
    q->clock_on = true; q->info.baud = 115200; q->info.state = 1;
    struct hci_dev h = {.q = q, .dev = {.q = q}};
    struct qca_btsoc_version version;
    memset(&version, 0, sizeof(version));
    r->step = 1;
    int e = qca_read_soc_version(&h, &version, QCA_WCN6855);
    if (!e) {
        q->info.product = version.product_id; q->info.soc = version.soc_id;
        q->info.rom = version.rom_ver; q->info.patch = version.patch_ver;
        r->product = version.product_id; r->soc = version.soc_id; r->rom = version.rom_ver; r->patch = version.patch_ver;
        qbt_linux_log(q, 6, "ROM version read: product %08x soc %08x rom %04x patch %04x", r->product, r->soc, r->rom, r->patch);
    } else {
        qbt_linux_log(q, 3, "ROM version not read (%d): no answer to the first command at 115200", e);
    }
    if (!e && speed != 115200) {
        r->step = 2;
        e = set_speed(q, speed, baud);
        r->speed_reply = q->speed_reply;
        qbt_linux_log(q, e ? 3 : 6, "baud %u: %s (%d), the controller %s the vendor command at the new rate", speed,
                      e ? "failed" : "switched", e, q->speed_reply ? "acknowledged" : "did not acknowledge");
    }
    if (!e) {
        r->step = 3;
        e = qca_uart_setup(&h, baud, QCA_WCN6855, version, NULL, NULL);
        qbt_linux_log(q, e ? 3 : 6, "rampatch and NVM %s (%d): TLV segments %llu, acknowledged %llu, last status %llu, build %s",
                      e ? "failed" : "sent", e, (unsigned long long)q->stats.tlv_sent, (unsigned long long)q->stats.tlv_acks,
                      (unsigned long long)q->stats.tlv_final_status, q->info.firmware[0] ? q->info.firmware : "-");
    }
    if (!e) {
        r->step = 4;
        e = __hci_reset_sync(&h);
        qbt_linux_log(q, e ? 3 : 6, "HCI Reset %s (%d)", e ? "failed" : "ok", e);
    }
    if (!e) {
        r->step = 5;
        struct sk_buff *s = __hci_cmd_sync(&h, HCI_OP_READ_BD_ADDR, 0, NULL, HCI_INIT_TIMEOUT);
        if (IS_ERR(s)) {
            e = PTR_ERR(s);
        } else {
            /* Status, then the address least significant byte first. */
            if (s->len != 7) e = -EIO;
            else for (unsigned i = 0; i < 6; i++) r->bdaddr[i] = s->data[6 - i];
            kfree_skb(s);
        }
        if (e) qbt_linux_log(q, 3, "Read BD_ADDR failed (%d)", e);
        else qbt_linux_log(q, 6, "BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x", r->bdaddr[0], r->bdaddr[1], r->bdaddr[2],
                           r->bdaddr[3], r->bdaddr[4], r->bdaddr[5]);
    }
    if (!e) {
        /* As the component's qbt_boot: the controller runs in-band sleep from here on. */
        q->ibs = true; q->tx_state = QBT_ASLEEP; q->rx_awake = false;
        r->step = 6;
    }
    __atomic_store_n(&startup_owner, NULL, __ATOMIC_RELEASE);
    q->info.error = e; q->info.state = e ? 3 : 2;
    if (e) {q->ibs = false; q->command_length = q->command_offset = 0; q->retry_at = q->idle_at = 0;}
    r->error = e;
    r->tlv_sent = q->stats.tlv_sent; r->tlv_acks = q->stats.tlv_acks; r->tlv_final_status = q->stats.tlv_final_status;
    r->hardware_errors = q->stats.hardware_errors;
    return e;
}
