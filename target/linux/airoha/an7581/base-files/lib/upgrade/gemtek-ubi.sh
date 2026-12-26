#!/bin/sh

# Validate the running layout, not just a board name or saved UCI version.

# Vendor layout (what the chainloader and vendor U-Boot actually agree with,
# see docs/XR1710G rescue playbook): vendor@0 ro, chainloader@0x600000 ro,
# ubi@0x700000, reserved_bmt@0x1be00000.  The XR1710G lives on this layout
# since the 0x20000 experiment bricked the boot chain; the openwrt-U-Boot
# bl2/ubi@0x20000 layout below only applies to the xg2010g family.
gemtek_vendor_layout_check() {
	local dev attached="" volume found bytes rootdisk volnode enforced=""

	[ "$(cat /sys/class/mtd/mtd0/name)" = vendor ] &&
	[ "$(cat /sys/class/mtd/mtd0/offset)" = 0 ] &&
	[ "$(cat /sys/class/mtd/mtd0/size)" = 6291456 ] || return 1
	[ "$(cat /sys/class/mtd/mtd1/name)" = chainloader ] &&
	[ "$(cat /sys/class/mtd/mtd1/offset)" = 6291456 ] || return 1
	[ "$(cat /sys/class/mtd/mtd2/name)" = ubi ] &&
	[ "$(cat /sys/class/mtd/mtd2/offset)" = 7340032 ] || return 1
	[ "$(cat /sys/class/mtd/mtd3/name)" = reserved_bmt ] || return 1

	for dev in /sys/class/ubi/ubi[0-9]*; do
		[ -r "$dev/mtd_num" ] || continue
		[ "$(cat "$dev/mtd_num")" = 2 ] && attached="$dev"
	done
	[ -n "$attached" ] || return 1

	for volume in ubootenv ubootenv2 factory fit; do
		found=""
		for dev in "$attached"_*; do
			[ -r "$dev/name" ] || continue
			[ "$(cat "$dev/name")" = "$volume" ] || continue
			bytes=$(cat "$dev/data_bytes")
			case "$bytes" in ''|*[!0-9]*) return 1 ;; esac
			found="$dev"
		done
		[ -n "$found" ] || return 1
		[ "$volume" = fit ] || continue
		[ "$(cat "$found/data_bytes")" -gt 0 ] || return 1
	done

	# If the bootloader exposed chosen/rootdisk and the volume phandles,
	# they must agree that we boot from this UBI's fit volume.
	rootdisk=/sys/firmware/devicetree/base/chosen/rootdisk
	[ -s "$rootdisk" ] || return 0
	for volnode in /sys/class/mtd/mtd2/of_node/volumes/*; do
		[ -r "$volnode/volname" ] || continue
		enforced=1
		[ "$(cat "$volnode/volname")" = fit ] || continue
		[ -r "$volnode/phandle" ] || continue
		# Command substitution removes the NUL terminator from DT string properties.
		[ "$(md5sum "$rootdisk" | cut -d' ' -f1)" = \
			"$(md5sum "$volnode/phandle" | cut -d' ' -f1)" ] && return 0
	done
	[ -z "$enforced" ] || return 1
	return 0
}

gemtek_ubi_layout_check() {
	local board="${1:-$(board_name)}" mtd bl2="" ubi="" dev attached=""
	local count=0 volume found bytes rootdisk

	case "$board" in
		gemtek,xr1710g-ubi)
			gemtek_vendor_layout_check
			return $?
			;;
		gemtek,xg2010g-ubi|gemtek,xg2010g-2g|\
		gemtek,xg2010g-2g-ubi) ;;
		*) return 1 ;;
	esac
	for mtd in /sys/class/mtd/mtd[0-9]*; do
		[ -r "$mtd/name" ] || continue
		count=$((count + 1))
		case "$(cat "$mtd/name")" in
			bl2) bl2="$mtd" ;;
			ubi) ubi="$mtd" ;;
		esac
	done
	[ "$count" = 2 ] && [ -n "$bl2" ] && [ -n "$ubi" ] || return 1
	[ "$(cat "$bl2/offset")" = 0 ] &&
	[ "$(cat "$bl2/size")" = 131072 ] &&
	[ "$(cat "$ubi/offset")" = 131072 ] || return 1

	for dev in /sys/class/ubi/ubi[0-9]*; do
		[ -r "$dev/mtd_num" ] || continue
		[ "$(cat "$dev/mtd_num")" = "${ubi##*/mtd}" ] && attached="$dev"
	done
	[ -n "$attached" ] || return 1
	for volume in fip ubootenv ubootenv2 factory fit; do
		found=""
		for dev in "$attached"_*; do
			[ -r "$dev/name" ] || continue
			[ "$(cat "$dev/name")" = "$volume" ] || continue
			bytes=$(cat "$dev/data_bytes")
			case "$bytes" in ''|*[!0-9]*) return 1 ;; esac
			[ "$bytes" -gt 0 ] || return 1
			found=1
		done
		[ "$found" = 1 ] || return 1
	done

	# fit_do_upgrade follows this phandle; it must target this UBI's fit.
	rootdisk=/sys/firmware/devicetree/base/chosen/rootdisk
	[ -s "$rootdisk" ] || return 1
	for dev in "$ubi"/of_node/volumes/*; do
		[ -r "$dev/volname" ] && [ -r "$dev/phandle" ] || continue
		# Command substitution removes the NUL terminator from DT string properties.
		[ "$(cat "$dev/volname")" = fit ] || continue
		# Compare binary phandles without relying on optional tr/cmp packages.
		[ "$(md5sum "$rootdisk" | cut -d' ' -f1)" = \
			"$(md5sum "$dev/phandle" | cut -d' ' -f1)" ] && return 0
	done
	return 1
}

gemtek_ubi_compat_migrate() {
	local board="${1:-$(board_name)}" version
	case "$board" in
		gemtek,xg2010g-ubi|gemtek,xg2010g-2g|\
		gemtek,xg2010g-2g-ubi|gemtek,xr1710g-ubi) ;;
		*) return 0 ;;
	esac
	uci -q get 'system.@system[0]' >/dev/null || return 1
	version=$(uci -q get 'system.@system[0].compat_version')
	case "$version" in
		2.0) return 0 ;;
		""|1.0) ;;
		*) return 1 ;;
	esac
	gemtek_ubi_layout_check "$board" || {
		echo "Gemtek UBI layout is not verified; compatibility version unchanged." >&2
		return 1
	}
	uci set 'system.@system[0].compat_version=2.0' && uci commit system
}
