# SPDX-License-Identifier: GPL-2.0-only
# Shared Wi-Fi / WOE IRQ and mt76-tx worker CPU affinity tuning for ZTE
# ZX279133 (2-core) and ZX279132 (4-core) boards.

zte_wifi_set_irq_mask() {
	local irq="$1" mask="$2"
	case "$irq" in
	''|*[!0-9]*) return 0 ;;
	esac
	[ -w "/proc/irq/$irq/smp_affinity" ] && \
		printf '%x' "$mask" > "/proc/irq/$irq/smp_affinity" 2>/dev/null
}

zte_wifi_pin_tx_kthreads() {
	local mask="$1" hex_mask pid_dir pid comm cmd

	[ -d /sys/module/mt76 ] || return 0
	command -v taskset >/dev/null 2>&1 || return 0
	case "$mask" in
	''|*[!0-9]*) return 0 ;;
	esac
	hex_mask=$(printf '%x' "$mask")
	for pid_dir in /proc/[0-9]*; do
		[ -r "$pid_dir/comm" ] || continue
		[ ! -e "$pid_dir/exe" ] || continue
		cmd=""
		IFS= read -r cmd < "$pid_dir/cmdline" 2>/dev/null || true
		[ -z "$cmd" ] || continue
		IFS= read -r comm < "$pid_dir/comm" 2>/dev/null || continue
		case "$comm" in
		mt76-tx*)
			pid="${pid_dir##*/}"
			case "$pid" in
			''|*[!0-9]*) continue ;;
			esac
			taskset -p "$hex_mask" "$pid" >/dev/null 2>&1 || true
			;;
		esac
	done
}

zte_wifi_tune_irqs() {
	local ncpu dev vendor device msi has_msi legacy_irq line irq mask
	local has_mt_hif mt_pri_mask mt_hif_mask ath_mask
	[ -r /proc/interrupts ] || return 0
	ncpu=$(grep -c '^processor[[:space:]]*:' /proc/cpuinfo 2>/dev/null || echo 1)
	[ "$ncpu" -ge 2 ] 2>/dev/null || return 0

	has_mt_hif=0
	grep -Eq 'mt7915e[-_]hif' /proc/interrupts 2>/dev/null && has_mt_hif=1
	if [ "$ncpu" -ge 4 ]; then
		# 4-core ZX279132: keep CPU0..1 for NPU/PON/USB3 and co-locate
		# Band 0 (mt7915e + zx-woe0*) on CPU2 (0x4) and Band 1 5 GHz
		# (mt7915e-hif + zx-woe1*) on CPU3 (0x8) for L1/NAPI/SPSC locality.
		mt_pri_mask=4
		mt_hif_mask=8
		ath_mask=8
	else
		# 2-core ZX279133 (1-HIF, 2-HIF MT7916, or QCN9224): isolate all
		# Wi-Fi/WOE/PCIe-MSI IRQs onto CPU1 (0x2) away from NPU/IDM CPU0.
		mt_pri_mask=2
		mt_hif_mask=2
		ath_mask=2
	fi

	for dev in /sys/bus/pci/devices/*; do
		[ -r "$dev/vendor" ] || continue
		read -r vendor < "$dev/vendor" 2>/dev/null || continue
		case "$vendor" in
		0x17cb) mask="$ath_mask" ;;
		0x14c3)
			mask="$mt_hif_mask"
			device=""
			if [ -r "$dev/device" ]; then
				read -r device < "$dev/device" 2>/dev/null || device=""
			fi
			case "$device" in
			0x7906|0x7915) mask="$mt_pri_mask" ;;
			esac
			;;
		*) continue ;;
		esac
		has_msi=0
		if [ -d "$dev/msi_irqs" ]; then
			for msi in "$dev"/msi_irqs/*; do
				[ -e "$msi" ] || continue
				has_msi=1
				zte_wifi_set_irq_mask "${msi##*/}" "$mask"
			done
		fi
		if [ "$has_msi" = "0" ] && [ -r "$dev/irq" ]; then
			read -r legacy_irq < "$dev/irq" 2>/dev/null || legacy_irq=""
			[ -n "$legacy_irq" ] && [ "$legacy_irq" != "0" ] && \
				zte_wifi_set_irq_mask "$legacy_irq" "$mask"
		fi
	done

	while IFS= read -r line; do
		irq="${line%%:*}"
		irq="${irq#"${irq%%[![:space:]]*}"}"
		case "$irq" in
		''|*[!0-9]*) continue ;;
		esac
		case "$line" in
		*zx-woe1*)
			[ "$ncpu" -ge 4 ] && mask=8 || mask=2
			zte_wifi_set_irq_mask "$irq" "$mask"
			;;
		*zx-woe0*)
			[ "$ncpu" -ge 4 ] && mask=4 || mask=2
			zte_wifi_set_irq_mask "$irq" "$mask"
			;;
		*zx-woe-tx*)
			[ "$ncpu" -ge 4 ] && mask=4 || mask=2
			zte_wifi_set_irq_mask "$irq" "$mask"
			;;
		*mt7915e-hif*|*mt7915e_hif*)
			zte_wifi_set_irq_mask "$irq" "$mt_hif_mask"
			;;
		*mt7915e*)
			zte_wifi_set_irq_mask "$irq" "$mt_pri_mask"
			;;
		*zx-woe-rx*)
			[ "$ncpu" -ge 4 ] && mask=8 || mask=2
			zte_wifi_set_irq_mask "$irq" "$mask"
			;;
		*ath12k*)
			zte_wifi_set_irq_mask "$irq" "$ath_mask"
			;;
		esac
	done < /proc/interrupts

	# Keep mt76-tx worker kthreads off NPU/PON CPU0 (and CPU0..1 on 4-core
	# ZX279132) by co-locating them with the active 5 GHz / primary HIF core.
	if [ "$ncpu" -ge 4 ] && [ "$has_mt_hif" = "0" ]; then
		zte_wifi_pin_tx_kthreads "$mt_pri_mask"
	else
		zte_wifi_pin_tx_kthreads "$mt_hif_mask"
	fi
}
