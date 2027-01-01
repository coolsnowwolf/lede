#!/bin/sh
# Run with sh and ucode-mod-fs. No changes to real devices or process affinity.
set -eu

src="$(dirname "$0")/../files/usr/libexec/network/packet-steering.uc"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
sed "s|/sys/|$tmp/sys/|g; s|/proc/|$tmp/proc/|g" "$src" > "$tmp/steer.uc"
net="$tmp/sys/class/net"
for cpu in 0 1 2 3; do
	dir="$tmp/sys/bus/cpu/devices/cpu$cpu/topology"
	mkdir -p "$dir"
	echo "$cpu" > "$dir/core_id"
done

mkdir -p "$tmp/fe/of_node"
printf 'airoha,en7581-eth\000' > "$tmp/fe/of_node/compatible"
ln -s /drivers/airoha_eth "$tmp/fe/driver"
for dev in eth0 eth1 eth2 pon0; do
	mkdir -p "$net/$dev"
	ln -s "$tmp/fe" "$net/$dev/device"
	for n in 0 1 2 3 10 15 21 31; do
		q="$net/$dev/queues/rx-$n"
		mkdir -p "$q"
		echo unset > "$q/rps_cpus"
		echo unset > "$q/rps_flow_cnt"
	done
done

check_all() {
	for file in "$net"/*/queues/*/"$1"; do
		[ "$(cat "$file")" = "$2" ] || { echo "Unexpected value in $file" >&2; exit 1; }
	done
}

port_masks() {
	for dev in eth0 eth1 eth2 pon0; do
		q="$net/$dev/queues"
		mask="$(cat "$q/rx-0/rps_cpus")"
		for file in "$q"/*/rps_cpus; do
			[ "$(cat "$file")" = "$mask" ] || exit 1
		done
		echo "$mask"
	done
}

ucode "$tmp/steer.uc" -n 1 2>/dev/null
check_all rps_cpus unset
check_all rps_flow_cnt unset
ucode "$tmp/steer.uc" -l 128 1
check_all rps_flow_cnt 128
masks="$(port_masks)"
[ "$(echo "$masks" | sort | tr -d '\n')" = 1248 ]
echo 0 > "$tmp/sys/bus/cpu/devices/cpu1/online"
ucode "$tmp/steer.uc" ''
masks="$(port_masks)"
[ "$(echo "$masks" | sort -u | tr -d '\n')" = 148 ]

# Two unrelated NICs precede the GDM ports. With CPU1 offline, the first
# port must use a free online CPU, even when CPU IDs are not list indices.
for dev in a b z; do
	mkdir -p "$tmp/$dev" "$net/$dev/queues/rx-0"
	ln -s /drivers/other "$tmp/$dev/driver"
	ln -s "$tmp/$dev" "$net/$dev/device"
	echo unset > "$net/$dev/queues/rx-0/rps_cpus"
done
mask() { cat "$net/$1/queues/rx-0/rps_cpus"; }
ucode "$tmp/steer.uc" 1
first="$(mask eth0)"
case "$first" in 1|4|8) ;; *) exit 1 ;; esac
[ "$first" != "$(mask a)" ] && [ "$first" != "$(mask b)" ] || exit 1
unrelated="$(mask a) $(mask b) $(mask z)"
ln -sf /drivers/other "$tmp/fe/driver"
ucode "$tmp/steer.uc" 1
[ "$unrelated" = "$(mask a) $(mask b) $(mask z)" ]
ln -sf /drivers/airoha_eth "$tmp/fe/driver"
for dev in a b z; do mv "$net/$dev" "$tmp/$dev/net"; done

# The CPU mask must use the actual ID, not the index in the online list.
for cpu in 0 1 2; do
	echo 0 > "$tmp/sys/bus/cpu/devices/cpu$cpu/online"
done
ucode "$tmp/steer.uc" 1
check_all rps_cpus 8
for cpu in 0 1 2; do
	echo 1 > "$tmp/sys/bus/cpu/devices/cpu$cpu/online"
done
ucode "$tmp/steer.uc" 1
masks="$(port_masks)"
[ "$(echo "$masks" | sort | tr -d '\n')" = 1248 ]
ucode "$tmp/steer.uc" 2
check_all rps_cpus f
ucode "$tmp/steer.uc" 0
check_all rps_cpus 0

# Other chips and unrelated drivers retain the generic policy.
rm "$tmp/fe/of_node/compatible"
ucode "$tmp/steer.uc" 1
check_all rps_cpus 1
ucode "$tmp/steer.uc" 0
printf 'airoha,an7583-eth\000airoha,en7581-eth\000' > "$tmp/fe/of_node/compatible"
ucode "$tmp/steer.uc" 1
check_all rps_cpus 1
ucode "$tmp/steer.uc" 0
printf 'airoha,en7581-eth-other\000' > "$tmp/fe/of_node/compatible"
ucode "$tmp/steer.uc" 1
check_all rps_cpus 1
ucode "$tmp/steer.uc" 0
printf 'airoha,en7581-eth\000' > "$tmp/fe/of_node/compatible"
ln -sf /drivers/other "$tmp/fe/driver"
ucode "$tmp/steer.uc" 1
check_all rps_cpus 1
echo 'Airoha packet steering: PASS'
