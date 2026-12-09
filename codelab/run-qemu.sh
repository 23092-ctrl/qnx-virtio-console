#!/usr/bin/env bash
# Boots the mkqnximage QEMU image with one virtio-console device. Port 0's host end is a Unix
# socket, ~/qnx-vm/console.sock; ssh -p 2222 root@localhost reaches QNX.
#   ./run-qemu.sh [vm-dir]      (default ~/qnx-vm)
set -euo pipefail
VM=${1:-$HOME/qnx-vm}
cd "$VM"
kvm=(-cpu max)
[ -w /dev/kvm ] && kvm=(-enable-kvm -cpu host)
rm -f console.sock
qemu-system-x86_64 "${kvm[@]}" -smp 2 -m 1G \
	-kernel output/ifs.bin -drive file=output/disk-qemu.vmdk,if=ide \
	-netdev user,id=net0,hostfwd=tcp::2222-:22 -device virtio-net-pci,netdev=net0 \
	-device virtio-serial-pci,id=vser0,disable-legacy=on,addr=0x4 \
	-chardev socket,id=con0,path="$VM/console.sock",server=on,wait=off \
	-device virtconsole,bus=vser0.0,chardev=con0 \
	-display none -serial file:console.log -pidfile qemu.pid -daemonize
echo "QNX is booting; port 0 of the virtio-console is $VM/console.sock"
