#!/bin/sh
set -eu
binary=$1
image=$2
if [ ! -x "$binary" ]; then
    echo "无法执行副屏接收器 $binary，请检查安装路径。" >&2
    exit 1
fi
if [ "${3:-}" = plugin ]; then
    # Keep the waiting screen and the USB LUN on the same bundled disk.
    cd "${binary%/*}"
    image="$PWD/$image"
    if [ ! -f "$image" ] || [ ! -r "$image" ] || [ ! -s "$image" ]; then
        echo 'USB 副屏应用缺少驱动盘，请重新安装。' >&2
        exit 1
    fi
fi
# The wireless handoff record lives in this file. Opening it must not truncate it.
exec 9>>/run/epass-remote-disp.lock
flock -n 9 || exit 1
g=/sys/kernel/config/usb_gadget/epass-display
ffs=/dev/ffs-display
child=
disk_loaded=0
hid_loaded=0
if [ "${3:-}" = plugin ]; then
    exec 8>>/run/epass-usb-plugin.lock
else
    exec 8>>/run/epass-usb-display.lock
fi
flock -n 8 || exit 1
prior=
cleanup() {
    trap '' TERM INT HUP
    set +e
    [ -z "$child" ] || kill "$child" 2>/dev/null
    if [ -r "$g/UDC" ] && [ -n "$(cat "$g/UDC")" ]; then echo '' >"$g/UDC"; fi
    [ -z "$child" ] || wait "$child"
    umount "$ffs" 2>/dev/null
    rm -f "$g/os_desc/c.1" "$g/configs/c.1/display" "$g/configs/c.1/disk" "$g/configs/c.1/input"
    for p in "$g/functions/ffs.display" "$g/functions/mass_storage.disk" "$g/functions/hid.input" "$g/configs/c.1" "$g/strings/0x409" "$g" "$ffs"; do
        [ ! -d "$p" ] || rmdir "$p"
    done
    if [ "$hid_loaded" = 1 ]; then rmmod usb_f_hid || echo 'HID 模块仍被占用' >&2; fi
    if [ "$disk_loaded" = 1 ]; then
        rmmod usb_f_mass_storage || echo '驱动盘模块仍被占用' >&2
    fi
    case "$prior" in
        '') ;;
        greeter) usbaioctl resume ;;
        *) usbaioctl select "$prior" || usbaioctl resume ;;
    esac
}
# Only legacy system receivers may use display or the old manual handoff.
# A rejected acquire must leave the current gadget completely untouched.
if [ "${3:-}" = plugin ]; then
    /usr/sbin/usbaioctl acquire display
elif ! reply=$(usbaioctl display); then
    case "$reply" in
        "ERR usage:"*) ;;
        *) exit 1 ;;
    esac
    prior=$(usbaioctl status)
    prior=${prior#*func=}
    prior=${prior%% *}
    case "$prior" in greeter|epass|mtp|fido) ;; *) exit 1 ;; esac
fi
trap cleanup EXIT
trap 'exit 1' TERM INT HUP
if [ -n "$prior" ]; then usbaioctl none; fi
mkdir -p "$g/strings/0x409" "$g/configs/c.1" "$g/functions/ffs.display" "$ffs"
echo 0x1d6b >"$g/idVendor"
echo 0x0205 >"$g/idProduct"
echo 0x0202 >"$g/bcdDevice"
echo 'ePass USB Display' >"$g/strings/0x409/product"
echo 1 >"$g/os_desc/use"
echo 0x21 >"$g/os_desc/b_vendor_code"
echo MSFT100 >"$g/os_desc/qw_sign"
ln -s "$g/configs/c.1" "$g/os_desc/c.1"
if [ "${3:-}" = plugin ] || [ -f "$image" ]; then
    modprobe usb_f_mass_storage
    disk_loaded=1
    mkdir "$g/functions/mass_storage.disk"
    lun="$g/functions/mass_storage.disk/lun.0"
    echo 1 >"$lun/ro"
    echo 1 >"$lun/cdrom"
    printf '%s\n' "$image" >"$lun/file"
    ln -s "$g/functions/mass_storage.disk" "$g/configs/c.1/disk"
else
    echo '当前内核或安装包未提供驱动盘，仅启用视频接口。' >&2
fi
ln -s "$g/functions/ffs.display" "$g/configs/c.1/display"
modprobe usb_f_hid
hid_loaded=1
hid=$g/functions/hid.input
mkdir "$hid"
echo 1 >"$hid/no_out_endpoint"
echo 9 >"$hid/report_length"
# 鼠标和键盘共用一个中断端点，报告 ID 分别为 1 和 2。
printf '%b' '\x05\x01\x09\x02\xa1\x01\x85\x01\x09\x01\xa1\x00' \
    '\x05\x09\x19\x01\x29\x03\x15\x00\x25\x01\x95\x03\x75\x01\x81\x02' \
    '\x95\x01\x75\x05\x81\x03\x05\x01\x09\x30\x09\x31\x09\x38' \
    '\x15\x81\x25\x7f\x75\x08\x95\x03\x81\x06\xc0\xc0' \
    '\x05\x01\x09\x06\xa1\x01\x85\x02\x05\x07\x19\xe0\x29\xe7' \
    '\x15\x00\x25\x01\x75\x01\x95\x08\x81\x02\x75\x08\x95\x01\x81\x03' \
    '\x19\x00\x29\x65\x15\x00\x25\x65\x75\x08\x95\x06\x81\x00\xc0' >"$hid/report_desc"
hid_dev=$(cat "$hid/dev")
ln -s "$hid" "$g/configs/c.1/input"
mount -t functionfs display "$ffs"
set -- /sys/class/udc/*
"$binary" --usb-endpoints "$g/UDC" "${1##*/}" "/dev/hidg${hid_dev#*:}" "$$" &
child=$!
wait "$child"
child=
