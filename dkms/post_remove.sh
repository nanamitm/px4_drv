#!/bin/sh
set -eu

modules=$(find /lib/modules/ -name 'px4_drv.ko*')
if [ -z "$modules" ]; then
    rm -fv /etc/udev/rules.d/90-px4.rules /etc/udev/rules.d/99-px4video.rules
    rm -fv /lib/firmware/it930x-firmware.bin
fi
