# qnx-virtio-console

**A virtio-console driver and a QEMU guest agent for QNX 8.0, so standard virtualization tools
can manage QNX virtual machines.** QNX 8.0 ships no virtio-console driver and no guest agent:
libvirt, Proxmox or OpenStack cannot ask a QNX guest for its IP address, its time or its OS,
run a command in it, or reboot it cleanly. With these two programs they can:

```
$ virsh domifaddr qnx --source agent
 vtnet0    52:54:00:12:34:56   ipv4       10.0.2.15/24
$ virsh guestinfo qnx --os --hostname
os.pretty-name      : QNX 8.0.0
hostname            : boat
$ virsh reboot qnx --mode agent
Domain 'qnx' is being rebooted
```

Built for the QNX Global Hackathon 2026, category **Low-level Software**.

**Demo video (2 min):** https://youtu.be/JgSbW9v5JsM

**Codelab (60 min):** [your first PCI driver on QNX 8.0](codelab/README.md): find the device,
drive it through DMA queues, then with interrupts, in about 300 lines.

## Why

QNX increasingly runs in virtual machines: software-defined-vehicle development, CI test farms,
virtual ECUs, cloud images. Virtualization stacks manage their guests through two standard
pieces: a **virtio-console** (virtio-serial) device that gives host and guest named byte
channels without networking, and a **guest agent** that answers the QEMU Guest Agent protocol
on one of those channels. Linux and Windows guests have both; QNX 8.0 has neither
(its SDP has `devc-ser8250`, `devc-serusb`, `devc-pty`, ... and `devr-virtio` for the random
number device, but no virtio-console).

## What it does

**`devc-virtio-console`**, a QNX driver (resource manager):

- Finds the device with QNX's PCI library (`pci_device_find`, `pci_device_attach`), maps its
  registers through the virtio vendor capabilities, and drives it with the virtio 1.x PCI
  transport: reset, feature negotiation (`VERSION_1`, `MULTIPORT`), split virtqueues in
  physically contiguous DMA memory.
- Speaks the multiport control protocol (device ready, port add/ready, port name, open/close),
  so every port the host defines appears by name, as on Linux:
  `/dev/virtio-ports/org.qemu.guest_agent.0`, `/dev/virtio-ports/<name>`.
- Each port supports blocking and non-blocking `read()`, `write()`, `select()`/`poll()`, a
  signal interrupting a blocked read (`EINTR`), and reports guest open/close to the host.
- One thread and one dispatch loop: client messages, and the device interrupt delivered as a
  pulse (`InterruptAttachEvent`). A slow timer pulse is a safety net.
- Receive flow control: a buffer is taken from the device only when the port's ring has room for
  it, so a fast host never loses data; the device simply waits.
- `/dev/virtio-ports/.status`: device, interrupt line and count, and per-port state and byte
  counters.

**`qnx-ga`**, a guest agent speaking the QEMU Guest Agent protocol (JSON, as `qemu-ga`):
`guest-sync`, `guest-sync-delimited`, `guest-ping`, `guest-info`, `guest-get-osinfo`,
`guest-get-host-name`, `guest-get-time`, `guest-set-time`, `guest-get-timezone`,
`guest-get-users`, `guest-get-vcpus`, `guest-get-fsinfo`, `guest-network-get-interfaces`,
`guest-exec`, `guest-exec-status`, `guest-shutdown` (reboot). Unknown commands get
`CommandNotFound`, as from `qemu-ga`.

### Where QNX is used

| What | How | Where |
|---|---|---|
| PCI discovery and ownership | `pci_device_find`, `pci_device_attach(OWNER)`, `pci_device_read_ba`, capability walk with `pci_device_cfg_rd*` | `src/virtio.c`, `vdev_open` |
| Device registers | `mmap_device_memory` on the BAR regions the virtio capabilities point to | `src/virtio.c` |
| DMA memory | `mmap(MAP_PHYS \| MAP_ANON)`, `mem_offset64` for the physical address of rings and buffers | `src/virtio.c`, `dma_alloc` |
| I/O privilege | `ThreadCtl(_NTO_TCTL_IO)`: the x86 PCI module reads configuration space with in/out | `src/virtio.c` |
| Interrupts | `InterruptAttachEvent` with `_NTO_INTR_FLAGS_TRK_MSK`, pulse into the dispatch loop, `InterruptUnmask` with the attach id | `src/console.c`, `on_irq` |
| Resource manager | `resmgr_attach` per port, `io_read`/`io_write`/`io_notify`/`io_unblock`/`io_close_ocb`; blocked readers kept by `rcvid_t` and answered later | `src/console.c` |
| Agent system data | `getifaddrs` with `AF_LINK` (MAC), `statvfs` (`f_basetype`: qnx6, ifs), syspage CPU count, `posix_spawn` for `guest-exec`, `sysmgr_reboot` | `src/qnx-ga.c` |

## Results

QNX 8.0 (x86_64) in QEMU 11.1 with KVM, as a libvirt 12.10 domain in the user session
(`scripts/qnx-libvirt.xml`), on a laptop.

**16 tests, all passing** (`tests/test_virtio.py`, with `tests/vport-test.c` on the QNX side):
ports published by name, 2 MiB each way checked byte by byte, round-trip latency, `poll()`
timeout and wake-up, `O_NONBLOCK` (`EAGAIN`), a signal interrupting a blocked read (`EINTR`),
guest open counting, and the agent through libvirt: connection state, ping and sync,
`virsh guestinfo`, `virsh domifaddr --source agent`, `virsh domtime`, `guest-exec`, an unknown
command, and power-off refused (see Limits).

| Measurement (3 runs) | Result |
|---|---|
| QNX → host, 2 MiB | 64-76 MB/s, 0 bytes wrong |
| host → QNX, 2 MiB | 79-86 MB/s, 0 bytes wrong |
| host → QNX → host, 1 byte | median 153-173 µs, p99 0.5-0.9 ms |

**With libvirt's own commands** (`scripts/qnx-libvirt.xml`, `virsh -c qemu:///session`):
`qemu-agent-command` (guest-ping), `domifaddr --source agent`, `domtime`,
`guestinfo --os --hostname --timezone --filesystem`, `guestvcpus`, `reboot --mode agent`
(QNX reboots), and `shutdown --mode agent` refused with a clear message.

## Build and run

Tested with **QNX SDP 8.0** (non-commercial QNX Everywhere license), target **x86_64 in QEMU**
with KVM, toolchain **qcc / GCC 12.2.0 (`gcc_ntox86_64`)**, host Arch Linux with QEMU 11.1 and
libvirt 12.10 (Ubuntu 22.04/24.04 are QNX's supported hosts).

```bash
# 1. Build for QNX
bash
source ~/qnx800/qnxsdp-env.sh
make                      # build/devc-virtio-console, build/qnx-ga, build/vport-test

# 2. A QNX image (once), made with mkqnximage from the SDP
mkdir -p ~/qnx-vm && (cd ~/qnx-vm && mkqnximage --type=qemu --arch=x86_64 --hostname=boat \
    --ip=dhcp --ssh-ident=$HOME/.ssh/id_ed25519.pub)

# 3a. Run it as a libvirt domain (user session, no root)
sed "s|HOME|$HOME|g" scripts/qnx-libvirt.xml > /tmp/qnx.xml
virsh -c qemu:///session define /tmp/qnx.xml && virsh -c qemu:///session start qnx
# 3b. ... or with plain QEMU and two ports whose host ends are Unix sockets
scripts/run-qemu.sh

# 4. Start the driver and the agent on QNX (over ssh, port 2222)
scripts/start-guest.sh

# 5. Use it
virsh -c qemu:///session domifaddr qnx --source agent
virsh -c qemu:///session guestinfo qnx --os --hostname
python3 -m pytest tests/ -v          # with the libvirt domain
```

`devc-virtio-console [-v] [-x] [-d index]`: `-v` logs the control protocol, `-x` tries MSI-X
(see Limits), `-d` picks the n-th device. `qnx-ga [-p port] [-v]`.

## Limits and open issues

- **Interrupts.** The driver uses the legacy INTx line. On this QNX image, a device whose INTx
  is routed to IRQ 10 received no interrupts (IRQ 11 works), so the libvirt domain places the
  controller in PCI slot 4. MSI-X is implemented (`-x`, one vector for all queues) but
  delivered no interrupts in our tests, although QNX's own `vtnet` driver uses MSI-X on the same
  VM; that is unresolved. Without interrupts the driver still works on its timer, at about
  100 ms latency.
- **Power-off.** `guest-shutdown` supports `reboot` only; QNX cannot power this machine off, and
  the agent says so instead of pretending.
- **Scope.** Up to 8 ports; the console port (port 0 as a terminal, resize events) and emergency
  write are not implemented; the agent has no file transfer (`guest-file-*`), no filesystem
  freeze, and runs `guest-exec` commands as root, as `qemu-ga` does.
- **Startup.** The driver and agent are started over ssh (`scripts/start-guest.sh`), not from
  the image's boot script.
- Tested in QEMU/KVM only.

## Layout

| Path | Contents |
|---|---|
| `src/virtio.c`, `src/virtio.h` | virtio 1.x PCI transport, split virtqueues, DMA memory |
| `src/console.c` | `devc-virtio-console`: multiport protocol, resource manager, interrupts |
| `src/qnx-ga.c` | `qnx-ga`: QEMU Guest Agent protocol, JSON parser, commands |
| `src/probe.c` | The first spike: find the device and read its virtio capabilities |
| `tests/vport-test.c`, `tests/test_virtio.py` | QNX-side test tool and the host test suite |
| `scripts/qnx-libvirt.xml` | libvirt domain (user session) with the agent channel and a test port |
| `scripts/run-qemu.sh`, `scripts/start-guest.sh` | Plain QEMU with two ports; deploy and start on QNX |
| `scripts/agent-exec.sh` | Runs a command on QNX through the guest agent (`guest-exec`) |
| `codelab/` | Codelab: your first PCI driver on QNX 8.0 (three steps, tested) |

## License and credits

MIT. Built with Claude Code (Anthropic's Claude), directed, reviewed and tested by the author.
Protocol references: the VIRTIO 1.2 specification (PCI transport, split virtqueues, console
device) and QEMU's guest agent schema (`qga/qapi-schema.json`).
