#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Start one lab node on this terminal (QEMU x86_64 with KVM).
#
#   run_x86.sh <N> <ifs> [<disk> [<mcast address:port> [<mcast address:port>]]]
#
# N: 1 to 9, the last digit of the MAC address. The image takes the node name
# nodeN and the address 10.0.0.N from it. All nodes with the same multicast
# address are on one network, which stays on this computer (localaddr).
# With a second one, the node has two network interfaces.
# The optional disk is a QNX6 image. Several nodes cannot share one.
# Exit with Ctrl-A x.

if [ $# -lt 2 ]; then
    echo "usage: $0 <N> <ifs> [<disk> [<mcast> [<mcast>]]]" >&2
    exit 2
fi

exec qemu-system-x86_64 -machine q35 -accel kvm -cpu host -smp 2 -m 1G -nographic \
    -kernel "$2" \
    ${3:+-drive "file=$3,if=none,format=raw,id=disk,cache=unsafe" \
        -device virtio-blk-pci,drive=disk} \
    -netdev socket,id=net0,mcast=${4:-230.0.0.1:1234},localaddr=127.0.0.1 \
    -device virtio-net-pci,netdev=net0,mac=52:54:00:00:00:0$1 \
    ${5:+-netdev socket,id=net1,mcast=$5,localaddr=127.0.0.1 \
        -device virtio-net-pci,netdev=net1,mac=52:54:00:00:01:0$1}
