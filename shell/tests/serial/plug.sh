#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# A stand-in adapter going in or coming out, in the folders the shell is
# pointed at (T48_SYS, T48_DEV): sysfs as the kernel lays it out for that kind
# of adapter, and the device, which is one of fakeport.py's terminals.
#   plug.sh in NAME KIND PTY     NAME ttyUSB0 or ttyACM0; KIND ftdi or acm; PTY 0 or 1
#   plug.sh out NAME
set -e
S=simdata/sys D=simdata/dev
mkdir -p "$S/class/tty" "$D" "$S/bus/usb-serial/drivers/ftdi_sio" "$S/bus/usb/drivers/cdc_acm"
case $1 in
in)
    name=$2 kind=$3 pty=$4
    usb=$S/devices/usb1/1-$((pty + 1)); intf=$usb/1-$((pty + 1)):1.0
    mkdir -p "$intf"
    echo 00 > "$intf/bInterfaceNumber"
    if [ "$kind" = ftdi ]; then
        printf '0403\n' > "$usb/idVendor"; printf '6001\n' > "$usb/idProduct"
        printf 'FTDI\n' > "$usb/manufacturer"; printf 'FT232R USB UART\n' > "$usb/product"; printf 'A10K1234\n' > "$usb/serial"
        port=$intf/$name
        mkdir -p "$port"
        echo 16 > "$port/latency_timer"
        ln -sfn "$(cd "$S/bus/usb-serial/drivers/ftdi_sio" && pwd)" "$port/driver"
    else
        printf '2e8a\n' > "$usb/idVendor"; printf '000a\n' > "$usb/idProduct"
        printf 'Raspberry Pi\n' > "$usb/manufacturer"; printf 'Pico\n' > "$usb/product"; printf 'E6614C311B\n' > "$usb/serial"
        port=$intf
        ln -sfn "$(cd "$S/bus/usb/drivers/cdc_acm" && pwd)" "$port/driver"
    fi
    # as the kernel has it: class/tty/NAME a link to the tty's own node, a new
    # one for each device, which is how the shell tells a device put back
    tty=$S/devices/virtual/tty/$name-$$
    mkdir -p "$tty"
    ln -sfn "$(cd "$port" && pwd)" "$tty/device"
    ln -sfn "$(cd "$tty" && pwd)" "$S/class/tty/$name"
    ln -sfn "$(cat simdata/pty$pty)" "$D/$name"
    ;;
out)
    rm -rf "$S/class/tty/$2" "$D/$2"
    ;;
esac
