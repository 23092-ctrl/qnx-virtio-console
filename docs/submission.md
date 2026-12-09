# Devpost submission: qnx-virtio-console

- **Project name:** qnx-virtio-console
- **Elevator pitch:** A virtio-console driver and a QEMU guest agent for QNX 8.0, so libvirt, Proxmox and OpenStack can see into and manage QNX virtual machines with their standard commands.
- **Category:** Low-level Software
- **Repository:** https://github.com/23092-ctrl/qnx-virtio-console
- **Video:** https://youtu.be/JgSbW9v5JsM
- **Built with:** qnx, c, virtio, pci, libvirt, qemu, python

---

## Inspiration

QNX increasingly runs in virtual machines: software-defined-vehicle development, CI test farms,
virtual ECUs, cloud images. Every virtualization stack manages its guests the same way: a
virtio-console device gives host and guest named byte channels without networking, and a guest
agent on one of them answers the host's questions. Linux and Windows guests have both. QNX 8.0
has neither: its SDP ships `devc-ser8250`, `devc-serusb`, `devc-pty`, `devr-virtio` (the random
number device), but no virtio-console driver and no guest agent. So libvirt cannot ask a QNX
guest for its IP address, its time or its OS, run a command in it, or reboot it cleanly.

## What it does

**`devc-virtio-console`**, a QNX driver (resource manager):

- finds the device with QNX's PCI library, maps its registers through the virtio vendor
  capabilities, and drives it with the virtio 1.x PCI transport: reset, feature negotiation
  (`VERSION_1`, `MULTIPORT`), split virtqueues in physically contiguous DMA memory;
- speaks the multiport control protocol, so every port the host defines appears by name, as on
  Linux: `/dev/virtio-ports/org.qemu.guest_agent.0`, `/dev/virtio-ports/<name>`;
- supports blocking and non-blocking `read()`, `write()`, `select()`/`poll()`, a signal
  interrupting a blocked read (`EINTR`), open/close reported to the host, and receive flow
  control so a fast host never loses data;
- one thread, one dispatch loop: client messages and the device interrupt, delivered as a pulse.

**`qnx-ga`**, a guest agent speaking the QEMU Guest Agent protocol: OS info, host name, time,
time zone, vCPUs, filesystems, network interfaces (with MAC addresses), command execution with
captured output, and reboot.

With both running, libvirt's standard commands work on QNX: `virsh domifaddr --source agent`,
`virsh guestinfo`, `virsh domtime`, `virsh guestvcpus`, `virsh qemu-agent-command`, and
`virsh reboot --mode agent`.

## How we built it (and where QNX is used)

| QNX feature | Use | Where |
|---|---|---|
| `pci_device_find`, `pci_device_attach(OWNER)`, `pci_device_read_ba`, config reads | find and own the device, walk its virtio capabilities | `src/virtio.c`, `vdev_open` |
| `ThreadCtl(_NTO_TCTL_IO)` | I/O privilege: the x86 PCI module reads configuration space with in/out | `src/virtio.c` |
| `mmap_device_memory` | map the common, notify, ISR and device-config structures | `src/virtio.c` |
| `mmap(MAP_PHYS \| MAP_ANON)`, `mem_offset64` | DMA memory for rings and buffers, and its physical address | `src/virtio.c`, `dma_alloc` |
| `InterruptAttachEvent(_NTO_INTR_FLAGS_TRK_MSK)`, `InterruptUnmask` | the device interrupt as a pulse in the dispatch loop | `src/console.c`, `on_irq` |
| Resource manager: `resmgr_attach`, `io_read`, `io_write`, `io_notify`, `io_unblock`, `io_close_ocb` | one path per port; blocked readers kept by `rcvid_t` and answered when data arrives | `src/console.c` |
| `getifaddrs` (`AF_LINK`), `statvfs` (`f_basetype`), syspage, `posix_spawn`, `sysmgr_reboot` | the agent's answers | `src/qnx-ga.c` |

About 1,550 lines of C for the driver and the agent (1,780 with the spike and the test tool). The virtio code follows the VIRTIO 1.2 specification; the agent follows
QEMU's guest agent schema.

## Results (QNX 8.0 in QEMU/KVM, as a libvirt domain)

- **16 / 16 tests** (`tests/test_virtio.py`, with a QNX-side tool): ports published by name,
  2 MiB each way checked byte by byte, latency, `poll()` timeout and wake-up, `O_NONBLOCK`,
  `EINTR`, guest open counting, and the agent through libvirt (connection state, ping and sync,
  `guestinfo`, `domifaddr`, `domtime`, `guest-exec`, unknown command, power-off refused).
- **Throughput: 64-86 MB/s each direction, 0 bytes wrong; round trip of 1 byte: median about
  0.16 ms** (host → QNX → host).
- **libvirt's own commands** work on QNX: `domifaddr --source agent` returns `10.0.2.15/24` and
  the MAC, `guestinfo` returns `QNX 8.0.0`, `reboot --mode agent` reboots QNX.

## Challenges we ran into

- **PCI configuration reads crashed** the driver until it asked for I/O privilege: the x86 PCI
  module uses in/out instructions.
- **`rcvid_t` is 64-bit on QNX 8.** Blocked readers were stored as `int`, so a signal could not
  interrupt them (the unblock pulse never matched). The tests caught it.
- **Data loss under load:** the driver copied device buffers into a ring and dropped what did not
  fit. It now takes a buffer only when the ring has room, so the device waits instead.
- **Interrupts:** unmasking needs the id returned by `InterruptAttachEvent`; libvirt turns ACPI
  off by default, without which QNX cannot route interrupts or mount its disks; and on this
  image a device routed to IRQ 10 received no interrupts, so the libvirt domain places the
  controller on IRQ 11.

## Accomplishments that we're proud of

A QNX guest that the standard virtualization toolchain can see into and manage, verified with
libvirt's own `virsh` commands, and a driver tested end to end with data checked byte by byte.

## What we learned

The QNX resource-manager model fits a multiport device naturally: each port is just another path
on the same dispatch loop, and the device interrupt is one more pulse on it.

## What's next

MSI-X interrupts (implemented behind `-x`, but they delivered no interrupts in our tests: open
issue), the console port (port 0 as a terminal, resize), file transfer and filesystem freeze in
the agent, starting both from the QNX image's boot script, and testing on QNX Hypervisor and on
cloud images.

## Limits (stated plainly)

INTx interrupts only in practice (see above); the agent can reboot but not power off this
machine; up to 8 ports; tested in QEMU/KVM, not on other hypervisors.

## Notes for the judges

- Solo project, written during the submission period; MIT licensed.
- I also submitted **QNX Maritime Supervisor** (Robotics & Medical) and **qnx-diag** (Automotive &
  Mobility). The three share no code: this one is a device driver and guest agent.
- Built with Claude Code (Anthropic's Claude), directed, reviewed and tested by me. Video
  narration: Piper TTS with the public-domain LJ Speech voice.
