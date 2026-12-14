# SPDX-License-Identifier: GPL-2.0

romfile_strings_gs3101() {
	local part_name="romfile"
	local idx;

	idx=$(find_mtd_index "$part_name")
	if [ -z "$idx" ]; then
		echo "romfile_strings_gs3101: partition $part_name not found" >&2
		return 1
	fi

	dd if="/dev/mtd${idx}" 2>/dev/null | \
		gunzip 2>/dev/null | \
		strings
}

romfile_attr_gs3101() {
	local attr="$1"
	local pattern="$2"

	romfile_strings_gs3101 | \
		sed -n -e "s/^.*$attr=\"\($pattern\)\".*\$/\1/p" | \
		grep -m 1 .
}

get_pon_serial_gs3101() {
	romfile_attr_gs3101 SerialNumber '[A-Z0-9]\{4\}[A-F0-9]\{8\}' && return 0

	echo "get_pon_serial_gs3101: could not find serial number" >&2
	return 1
}

get_pon_equipment_id_gs3101() {
	romfile_attr_gs3101 EquipmentId '[^"]\{1,20\}' && return 0

	echo "get_pon_equipment_id_gs3101: could not find equipment id" >&2
	return 1
}
