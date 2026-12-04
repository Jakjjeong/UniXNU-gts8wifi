/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The Galaxy Tab S8's Bluetooth start (Gts8QbtBoot.c): QcaBluetooth's Linux btqca sequence for the QCA6490 (WCN6855 family). */
#ifndef GTS8_QBT_BOOT_H
#define GTS8_QBT_BOOT_H
#include <stdint.h>
#include "qbt.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gts8_qbt_report {
    /* Last step reached: 1 ROM version, 2 baud switch, 3 rampatch and NVM download, 4 HCI Reset, 5 board address, 6 Read BD_ADDR,
     * 7 done. */
    unsigned step;
    int error;
    uint32_t product, soc;
    uint16_t rom, patch;
    /* The controller answered the vendor baud command at the new rate. */
    int speed_reply;
    /* The controller took the board's address (qca_set_bdaddr). */
    int bdaddr_set;
    uint64_t tlv_sent, tlv_acks, tlv_final_status, hardware_errors;
    /* Display order (most significant byte first). */
    uint8_t bdaddr[6];
};
/* Runs on the qbt executor with the UART at 115200: ROM version, the switch to `speed` (115200 keeps the rate), qca_uart_setup
 * as QCA_WCN6855 (rampatch qca/hpbtfw<rom>.tlv, NVM qca/hpnv<rom>.bin through firmware_get), HCI Reset, the board's `address`
 * (display order, most significant byte first; NULL keeps the controller's) and Read BD_ADDR. In-band sleep is on afterwards.
 * Each step is logged through the platform's log callback. Returns 0 or a negative errno. */
int gts8_qbt_boot(struct qbt *q, uint32_t speed, const uint8_t address[6], struct gts8_qbt_report *report);
#ifdef __cplusplus
}
#endif
#endif
