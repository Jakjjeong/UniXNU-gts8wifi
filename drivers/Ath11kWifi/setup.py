#!/usr/bin/env python3
"""Turns a checkout of UniXNU/Ath12kWifi (Linux ath12k + mac80211 + cfg80211 on XNU, WCN7850) into the same module with ath11k (WCN6855).

Usage: setup.py MODULE-DIRECTORY
The module's runtime, shim, MHI, QRTR, mac80211 and cfg80211 parts are used as they are. ath11k comes from the same pinned Linux tree.
Only the two files that name the driver (src/nw_wifi.c, src/nw_debug.c) are rewritten, into src11/, and the source list is changed."""
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
MODULE = Path(sys.argv[1]).resolve()
SOURCES = 'ce core dbring dp dp_rx dp_tx fw hal hal_rx hal_tx htc hw mac mhi p2p pci pcic peer qmi reg wmi'.split()
(MODULE / 'src11').mkdir(exist_ok=True)
shim = MODULE / 'shim11/linux'
shim.mkdir(parents=True, exist_ok=True)
shutil.copy(HERE / 'lx_ath11k.h', MODULE / 'shim11/lx_ath11k.h')
for name in ('suspend.h', 'of_irq.h'):
    (shim / name).write_text('/* provided by lx_pci.h and lx_ath11k.h */\n')
shutil.copy(HERE / 'prepare-ath11k.sh', MODULE / 'tools/prepare-ath11k.sh')


def swap(text, old, new):
    if text.count(old) < 1:
        raise SystemExit(f'the module changed: {old[:70]!r} not found')
    return text.replace(old, new)


def cut(text, first, last, new):
    at = text.index(first)
    return text[:at] + new + text[text.index(last, at):]


debug = (MODULE / 'src/nw_debug.c').read_text().replace('ath12k', 'ath11k')
debug = swap(debug, 'void __ath11k_warn(struct device *dev, const char *fmt, ...) { (void)dev;',
             'void ath11k_warn(struct ath11k_base *ab, const char *fmt, ...) { (void)ab;')
(MODULE / 'src11/nw_debug.c').write_text(debug)

wifi = (MODULE / 'src/nw_wifi.c').read_text()
wifi = swap(wifi, '#include "dp_cmn.h"\n', '#include "peer.h"\n')
wifi = swap(wifi, 'int ath12k_wifi7_pci_init(void);\nvoid ath12k_wifi7_pci_exit(void);', 'int lx_init_ath11k_pci_init(void);\nvoid lx_exit_ath11k_pci_exit(void);')
wifi = swap(wifi, 'ath12k_wifi7_pci_init()', 'lx_init_ath11k_pci_init()')
wifi = swap(wifi, 'ath12k_wifi7_pci_exit()', 'lx_exit_ath11k_pci_exit()')
wifi = swap(wifi, 'ath12k_debug_mask = 0;', 'ath11k_debug_mask = b->diagnostics;')
wifi = cut(wifi, '/* The firmware copies its image into the host memory', "/* What the endpoint's configuration space says", '')
wifi = swap(wifi, '  ddr_check(ab);\n', '')
wifi = swap(wifi, 'struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0)', 'struct ath11k *ar = g_hw->priv')
wifi = cut(wifi, "/* The driver's counts of transmit completions", 'void nw_wifi_link_state', 'void nw_wifi_tx_reasons(char *b, int n) { (void)n; b[0] = 0; }\n')
wifi = cut(wifi, '  struct ath12k_dp_link_peer_rate_info info', '  snprintf(text, size, "freq', '''  struct rate_info info = {}; u8 rssi = 0;
  spin_lock_bh(&ar->ab->base_lock);
  struct ath11k_peer *peer = ath11k_peer_find_by_addr(ar->ab, state.bssid);
  if (peer && peer->sta) { struct ath11k_sta *as = ath11k_sta_to_arsta(peer->sta); info = as->txrate; rssi = as->rssi_comb; }
  spin_unlock_bh(&ar->ab->base_lock);
  u32 rate = cfg80211_calculate_bitrate(&info);
  nw_mainline_rate_update(state.bssid, rate);
  if (rssi) {
    int signal = (s8)rssi;
    if (!test_bit(WMI_TLV_SERVICE_HW_DB2DBM_CONVERSION_SUPPORT, ar->ab->wmi_ab.svc_map)) signal += ATH11K_DEFAULT_NOISE_FLOOR;
    nw_mainline_signal_update(state.bssid, signal);
  }
  struct nw_wifi_status updated; nw_wifi_status_get(&updated);
''')
wifi = swap(wifi, 'info.txrate.', 'info.')
wifi = cut(wifi, '/* Entries a ring holds for its consumer', 'static void log_tap', '''/* Frames refused by the reorder engine and the receive DMA, by code. */
void nw_wifi_rx_state(char *b, int n) {
  b[0] = 0; if (!g_hw) return;
  struct ath11k *ar = g_hw->priv; struct ath11k_soc_dp_stats *st = &ar->ab->soc_stats; int o = 0;
  o += snprintf(b + o, n - o, "err %u push", st->err_ring_pkts);
  for (int i = 0; i < 4 && o < n; i++) o += snprintf(b + o, n - o, " %u", st->hal_reo_error[i]);
  for (int i = 0; i < HAL_REO_ENTR_RING_RXDMA_ECODE_MAX && o < n; i++) if (st->rxdma_error[i]) o += snprintf(b + o, n - o, " dma%d=%u", i, st->rxdma_error[i]);
  for (int i = 0; i < HAL_REO_DEST_RING_ERROR_CODE_MAX && o < n; i++) if (st->reo_error[i]) o += snprintf(b + o, n - o, " reo%d=%u", i, st->reo_error[i]);
  if (o < n) snprintf(b + o, n - o, "; queued %u, dropped %u", nw_rx_backlog(), nw_rx_dropped()); }
''')
wifi = re.sub(r'  if \(nw_board && nw_board->diagnostics && moved >= 20000.*?\n', '', wifi).replace('static u64 next, next_firmware;', 'static u64 next;')
(MODULE / 'src11/nw_wifi.c').write_text(wifi.replace('ath12k', 'ath11k').replace('ATH12K', 'ATH11K'))

lines = [line for line in (MODULE / 'tools/sources.txt').read_text().splitlines() if not line.startswith('ath12k:')]
lines = [line.replace('src/nw_wifi.c', 'src11/nw_wifi.c').replace('src/nw_debug.c', 'src11/nw_debug.c') for line in lines]
(MODULE / 'tools/sources-ath11k.txt').write_text('\n'.join(lines + [f'ath11k:{name}.c' for name in SOURCES]) + '\n')
subprocess.run(['bash', str(MODULE / 'tools/prepare-ath11k.sh')], check=True) if '--prepare' in sys.argv else None
