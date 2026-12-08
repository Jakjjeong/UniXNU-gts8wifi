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
                '\tif (!is_valid_ether_addr(ab->mac_addr) ||\n\t    (!ab->mac_addr[0] && ab->mac_addr[1] == 0x03 && ab->mac_addr[2] == 0x7f))\n\t\tnw_board_mac(mac_addr);\n'))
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
