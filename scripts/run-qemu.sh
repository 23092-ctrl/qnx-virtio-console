#!/usr/bin/env bash
# Boots the QNX 8.0 image made by mkqnximage with a virtio-serial (virtio-console) device and two
# ports: org.qemu.guest_agent.0 (for the guest agent) and org.example.test (for tests). Each
# port's host end is a Unix socket in the VM directory. ssh -p 2222 root@localhost.
#   scripts/run-qemu.sh [vm-dir]     (default ~/qnx-vm)
set -euo pipefail
VM=${1:-$HOME/qnx-vm}
cd "$VM"
kvm=(-cpu max)
[ -w /dev/kvm ] && kvm=(-enable-kvm -cpu host)
rm -f "$VM"/qga.sock "$VM"/test.sock
qemu-system-x86_64 "${kvm[@]}" -smp 2 -m 1G \
	-kernel output/ifs.bin -drive file=output/disk-qemu,format=raw,if=ide,id=drv0 \
	-netdev user,id=net0,hostfwd=tcp::2222-:22 -device virtio-net-pci,netdev=net0 \
	-device virtio-serial-pci,id=vser0,disable-legacy=on \
	-chardev socket,id=qga0,path="$VM/qga.sock",server=on,wait=off \
	-device virtserialport,bus=vser0.0,chardev=qga0,name=org.qemu.guest_agent.0 \
	-chardev socket,id=test0,path="$VM/test.sock",server=on,wait=off \
	-device virtserialport,bus=vser0.0,chardev=test0,name=org.example.test \
	-display none -serial file:"$VM/console.log" -pidfile "$VM/qemu.pid" -daemonize
echo "QNX VM started with virtio-serial (ports: $VM/qga.sock, $VM/test.sock)"
