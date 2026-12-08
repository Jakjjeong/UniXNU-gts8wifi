#!/bin/bash
# out/ath11k-src: the ath11k sources of the pinned Linux tree with the trace points replaced by empty ones (as tools/prepare.sh does for ath12k).
set -euo pipefail
cd "$(dirname "$0")/.."
A=$PWD/deps/linux/drivers/net/wireless/ath/ath11k; O=out/ath11k-src
rm -rf $O; mkdir -p $O
for f in $A/*.c $A/*.h; do ln -s $f $O/; done
rm -f $O/trace.h
{ echo "#ifndef LX_ATH11K_TRACE_H"; echo "#define LX_ATH11K_TRACE_H"; grep -ohE "trace_ath11k_[a-z_0-9]+" $A/*.c $A/*.h | sort -u | sed -e "/_enabled$/s/.*/#define &(...) 0/;t" -e "s/.*/#define &(...) ((void)0)/"; echo "#endif"; } > $O/trace.h
ln -sf $PWD/deps/linux/drivers/net/wireless/ath/spectral_common.h out/spectral_common.h
python3 - "$A" "$O" <<'PY'
import os, sys
A, O = sys.argv[1:]
def patch(name, *pairs):
    s = open(f'{A}/{name}').read()
    for old, new in pairs:
        assert s.count(old) == 1, (name, s.count(old), old[:60])
        s = s.replace(old, new, 1)
    os.remove(f'{O}/{name}'); open(f'{O}/{name}', 'w').write(s)
# The address the firmware reports stays; only an invalid one or the chip maker's default (00:03:7f) is replaced by the board's.
patch('mac.c', ('\tdevice_get_mac_address(ab->dev, mac_addr);\n',
                '\tif (!is_valid_ether_addr(ab->mac_addr) ||\n\t    (!ab->mac_addr[0] && ab->mac_addr[1] == 0x03 && ab->mac_addr[2] == 0x7f))\n\t\tnw_board_mac(mac_addr);\n'),
      # Management frames are sent by a work item, and the flush before a disconnect waits for them with the wiphy mutex held. The module has one
      # thread and puts ordinary work off while a mutex is held, so each disconnect waited its 5 s in vain (v186): sent as bottom-half work instead.
      ('\tqueue_work(ar->ab->workqueue_aux, &ar->wmi_mgmt_tx_work);', '\tqueue_work(system_bh_wq, &ar->wmi_mgmt_tx_work);'),
      # Taking a mutex that an outer wait holds would stop the module: then the frame waits for the ordinary queue, which runs once it is free.
      ('\t\tmutex_lock(&ar->conf_mutex);\n\t\tif (ar->allocated_vdev_map & (1LL << arvif->vdev_id)) {\n\t\t\t/* Fill in',
       '\t\tif (!mutex_trylock(&ar->conf_mutex)) {\n\t\t\tskb_queue_head(&ar->wmi_mgmt_tx_queue, skb);\n'
       '\t\t\tqueue_work(ar->ab->workqueue_aux, &ar->wmi_mgmt_tx_work);\n\t\t\treturn;\n\t\t}\n'
       '\t\tif (ar->allocated_vdev_map & (1LL << arvif->vdev_id)) {\n\t\t\t/* Fill in'))
# The channel list goes to the firmware without waiting for the end of its country (802.11d) scan. Linux waits up to 20 s on a thread of its own;
# here that wait held up the join that macOS had just asked for and gives up on after 10 s (v186).
patch('reg.c', ('\t\tif (ar->state_11d != ATH11K_11D_IDLE) {\n\t\t\tleft = wait', '\t\tif (0) {\n\t\t\tleft = wait'))
# Buffers taken from a destination ring go back to the refill ring even when none of them completed a frame (as in the ath12k copy).
patch('dp_rx.c', ('\tif (unlikely(!total_msdu_reaped))\n\t\tgoto exit;\n\n\tfor (i = 0; i < ab->num_radios; i++) {\n\t\tif (!num_buffs_reaped[i])',
                  '\tfor (i = 0; i < ab->num_radios; i++) {\n\t\tif (!num_buffs_reaped[i])'),
      ('\t\t\t\t\t   ab->hw_params.hal_params->rx_buf_rbm);\n\t}\nexit:\n\treturn total_msdu_reaped;',
       '\t\t\t\t\t   ab->hw_params.hal_params->rx_buf_rbm);\n\t}\n\treturn total_msdu_reaped;'))
patch('pci.c', ('module_init(ath11k_pci_init);', 'int lx_init_ath11k_pci_init(void) { return ath11k_pci_init(); }'))
# The vendor's choice of board data without a board-2.bin container: chips of the second foundry (bit 4 of the chip ID, cnss2) have their own.
patch('core.c', ('ath11k_core_fetch_board_data_api_1(ab, bd, ATH11K_DEFAULT_BOARD_FILE)',
                 'ath11k_core_fetch_board_data_api_1(ab, bd, ab->qmi.target.chip_id & 0x10 ? "boardg.bin" : ATH11K_DEFAULT_BOARD_FILE)'))
PY
