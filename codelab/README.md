# Codelab: your first PCI driver on QNX 8.0, with no hardware

*Written December 2026 for the QNX Global Hackathon. Every command and output below was run on
QNX SDP 8.0 (x86_64) in QEMU on a Linux laptop.*

You will write a driver for a real PCI device: the **virtio-console** that QEMU emulates. In
about 300 lines of C you will:

- find the device on the PCI bus with QNX's **PCI server library** (`libpci`), take ownership
  of it, and read its capabilities;
- map its registers with **`mmap_device_memory()`**, reset it, and agree on features;
- give it **DMA memory** (`mmap(MAP_PHYS)`, `mem_offset64()`) for two queues, and exchange data
  with the host through them;
- replace polling with its **interrupt, delivered as a pulse** (`InterruptAttachEvent()`), and
  measure what that changes: a round trip 20 times shorter, and a CPU that sleeps when idle.

No board, no oscilloscope: QEMU is the hardware, and a Python script on your host is the other
end of the wire.

> **A series of three QNX 8.0 codelabs**, each standalone, all run in QEMU with no hardware:
>
> | # | Codelab | QNX features |
> |---|---|---|
> | 1 | [A real-time watchdog](https://github.com/23092-ctrl/qnx-maritime-supervisor/tree/main/codelab) | pulses, message passing, a resource manager, priorities |
> | 2 | [Know within a millisecond that a process died](https://github.com/23092-ctrl/qnx-diag/tree/main/codelab) | process-manager events, registered events, `/proc`, zombies, `dumper` |
> | 3 | **Your first PCI driver** (this one) | `libpci`, DMA memory, virtqueues, interrupts as pulses |

Time: about 60 minutes, half of it the one-time setup.

| Step | Time | You will learn |
|---|---|---|
| [0. A QNX target with a virtio device](#step-0-a-qnx-target-with-a-virtio-device) | 20 min | Build and boot a QNX 8.0 image with an extra PCI device, no root |
| [1. Find the device](#step-1-find-the-device) | 10 min | `pci_device_find`, `pci_device_attach`, BARs, the capability list, I/O privilege |
| [2. Talk to it through DMA queues](#step-2-talk-to-it-through-dma-queues) | 15 min | Register mapping, the init sequence, virtqueues in physically contiguous memory |
| [3. Interrupts as pulses](#step-3-interrupts-as-pulses) | 10 min | `InterruptAttachEvent`, `MsgRegisterEvent`, `InterruptUnmask`, why it matters |
| [Exercises](#exercises) | open | Make it a file under `/dev`; read the port names |

```mermaid
flowchart LR
    H["host-echo.py<br/>(your Linux host)"] -- "Unix socket" --> Q["QEMU<br/>virtio-console device"]
    Q -- "DMA: writes your<br/>receive buffers" --> D["your driver<br/>(QNX process)"]
    D -- "DMA: reads your<br/>transmit buffers" --> Q
    Q -- "interrupt (step 3)" --> K["QNX kernel"]
    K -- pulse --> D
```

## What you need

- A Linux host (Ubuntu 22.04/24.04 are officially supported; this was written on Arch Linux),
  with Python 3 and QEMU (`qemu-system-x86_64`); `/dev/kvm` access makes it fast.
- A free non-commercial QNX license from [QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere),
  and **QNX SDP 8.0** installed with the QNX Software Center (default location `~/qnx800`).
- The code: [`codelab/`](.) in this repository.

| File | What it is |
|---|---|
| [`01_find.c`](01_find.c) | Step 1: find the device and list its virtio structures |
| [`codelab.h`](codelab.h) | Step 1's code as a function, `map_device()`, and `dma_alloc()`, used by steps 2 and 3 |
| [`02_echo.c`](02_echo.c) | Step 2: the driver, polling |
| [`03_irq.c`](03_irq.c) | Step 3: the same driver, interrupt-driven; it includes `02_echo.c` and replaces only `main()` |
| [`run-qemu.sh`](run-qemu.sh) | Boots QNX with the virtio-console device |
| [`host-echo.py`](host-echo.py) | The host end: sends lines, times their echo |

## Step 0: a QNX target with a virtio device

Load the SDP environment (the script is written for **bash**; from zsh, run `bash` first), and
build a QEMU image with `mkqnximage`, which ships with the SDP:

```bash
bash
source ~/qnx800/qnxsdp-env.sh
mkdir -p ~/qnx-vm && cd ~/qnx-vm
mkqnximage --type=qemu --arch=x86_64 --hostname=boat --ip=dhcp \
           --ssh-ident=$HOME/.ssh/id_ed25519.pub
```

`mkqnximage --run` would boot it, but with a network bridge that needs root, and without our
device. [`run-qemu.sh`](run-qemu.sh) boots the same image with user-mode networking (no root)
and adds the device:

```bash
-device virtio-serial-pci,id=vser0,disable-legacy=on,addr=0x4      # the PCI device
-chardev socket,id=con0,path=$HOME/qnx-vm/console.sock,server=on,wait=off
-device virtconsole,bus=vser0.0,chardev=con0                       # its port 0 -> a Unix socket
```

`disable-legacy=on` makes it a pure virtio 1.x device (PCI id `1af4:1043`); `addr=0x4` puts it
in slot 4, which routes its interrupt to IRQ 11 (see [Troubleshooting](#troubleshooting) for
why that matters). Boot, build, and copy the programs:

```bash
cd ~/projects/qnx-virtio-console/codelab      # wherever you cloned the repository
./run-qemu.sh
sleep 10 && ssh -p 2222 root@localhost uname -a
# QNX boat 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
make                                          # 01_find, 02_echo, 03_irq (qcc, -lpci)
scp -P 2222 01_find 02_echo 03_irq root@localhost:/tmp/
```

> **Checkpoint:** `uname -a` over ssh prints `QNX ... 8.0.0`, and `make` prints three `qcc`
> lines and no warnings. If ssh is refused, wait a few more seconds: `~/qnx-vm/console.log`
> ends with `Startup complete` when QNX is up.

## Step 1: find the device

On QNX a driver is an ordinary process. It finds its device through the **PCI server**, with
[`01_find.c`](01_find.c):

```c
ThreadCtl(_NTO_TCTL_IO, 0);                       /* I/O privilege: see below */
pci_bdf_t bdf = pci_device_find(0, 0x1af4, 0x1043, PCI_CCODE_ANY);
pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_e_OWNER, &err);
pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);   /* base address registers */
pci_device_cfg_rd8(bdf, 0x34, &ptr);              /* first capability; then follow "next" */
```

- `pci_device_find(index, vendor, device, class)` returns the device's bus/device/function,
  `bdf`; `index` picks the n-th match.
- `pci_device_attach(..., OWNER)` makes you its owner: no other driver can attach to it while you
  hold it.
- **`ThreadCtl(_NTO_TCTL_IO)` first.** On x86, libpci reads configuration space with `in`/`out`
  instructions, which a thread may execute only once it has I/O privilege. Without it, the first
  configuration read kills your process with `SIGSEGV`, not an error code. (The process must run
  as root to get it.)

A virtio device does not put its registers at fixed places. It lists them in **vendor-specific
capabilities** (id `0x09`) in configuration space: for each structure, which BAR and at what
offset. Run it:

```
# /tmp/01_find
virtio-console at bus 0, device 4, function 0
  BAR1: memory at 0xfebd2000
  BAR4: memory at 0xfe004000
  capability 0x11 (MSI-X)
  virtio PCI configuration access BAR0 + 0x0000, 0 bytes
  virtio notifications            BAR4 + 0x3000, 4096 bytes
  virtio device configuration     BAR4 + 0x2000, 4096 bytes
  virtio interrupt status         BAR4 + 0x1000, 4096 bytes
  virtio common configuration     BAR4 + 0x0000, 4096 bytes
```

Everything we need is in BAR4: the **common configuration** (reset, features, queues), where
to **notify** the device, and the **interrupt status**. `map_device()` in
[`codelab.h`](codelab.h) is this same walk, with one addition per structure:

```c
void *p = mmap_device_memory(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, ba[i].addr + off);
```

`PROT_NOCACHE` matters: these are device registers, and every read and write must reach the
device, not a cache. It also turns on memory decoding and **bus mastering** in the PCI command
register: without bus mastering, the device may not read or write your memory by DMA.

> **Checkpoint:** you see `virtio-console at bus 0, device 4` and four virtio structures in
> BAR4. `no virtio-console device` means QEMU was started without the device: use
> `run-qemu.sh`.

## Step 2: talk to it through DMA queues

Now [`02_echo.c`](02_echo.c) drives the device. It does three things.

**1. The initialization sequence** (VIRTIO 1.2, section 3.1.1), written to the `status`
register in the common configuration:

```c
C8(STATUS) = 0;                    /* reset, and wait until it reads back 0 */
C8(STATUS) = 1 | 2;                /* ACKNOWLEDGE (found it), DRIVER (we can drive it) */
C32(DFSELECT) = 1;                 /* device features, bits 32-63 ...           */
if (!(C32(DF) & 1)) ...            /* ... bit 32 = VERSION_1: a modern device    */
C32(GFSELECT) = 1; C32(GF) = 1;    /* we accept VERSION_1 and nothing else       */
C8(STATUS) |= 8;                   /* FEATURES_OK; read it back: the device may refuse */
/* set up the queues */
C8(STATUS) |= 4;                   /* DRIVER_OK: the device is live */
```

By not accepting `MULTIPORT` (feature bit 1), we get a simple device: one port, port 0, with one
receive queue (0) and one transmit queue (1).

**2. Two virtqueues in DMA memory.** A virtqueue is three small tables in *your* memory, which
the device reads and writes on its own:

```c
struct desc  { uint64_t addr; uint32_t len; uint16_t flags, next; };          /* your buffers   */
struct avail { uint16_t flags, idx, ring[QSIZE]; };                           /* you -> device  */
struct used  { uint16_t flags, idx; struct { uint32_t id, len; } ring[QSIZE]; }; /* device -> you */
```

You put a buffer's number in `avail.ring` and increment `avail.idx`; the device processes it
and puts the same number in `used.ring`, with how many bytes it wrote, and increments
`used.idx`. Since the device reads this memory by DMA, it needs **physical addresses**, of
memory that stays put and is contiguous. On QNX:

```c
void *p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE,
               MAP_PHYS | MAP_ANON | MAP_SHARED, NOFD, 0);   /* physically contiguous */
mem_offset64(p, NOFD, len, &phys, NULL);                     /* ... and its physical address */
```

`setup_queue()` allocates the tables and `QSIZE` buffers this way, writes each buffer's
**physical** address into its descriptor, and tells the device where the tables are
(`Q_DESC`, `Q_DRIVER`, `Q_DEVICE`). Handing a buffer to the device is `offer()`:

```c
q->avail->ring[q->avail->idx % QSIZE] = id;
__sync_synchronize();          /* the device must see the entry before the new index */
q->avail->idx++;
__sync_synchronize();
*q->kick = q->index;           /* "notify": look at queue `index` */
```

The barrier is not decoration: without it the compiler or the CPU may make the new index visible
before the entry it announces, and the device would read a stale buffer number.

**3. The echo.** All 8 receive buffers are offered empty, flagged `WRITE` (the device writes
into them). `service()` takes every buffer the device has filled since last time, upper-cases
it, sends it back on the transmit queue, and offers the receive buffer again. `main()` calls it
every millisecond.

Run it with **two terminals**. The host end must connect first: QEMU drops what the guest writes
to a port while nobody is connected, and the driver starts by saying hello.

```bash
# terminal 1 (host)
python3 host-echo.py 300
# terminal 2
ssh -p 2222 root@localhost /tmp/02_echo 6
```

```
# terminal 2
device ready: 64 queues offered, using 0 (receive) and 1 (transmit)
300 buffers echoed, device checked 2969 times in 6 s
# terminal 1
waiting for the driver...
from QNX: hello from QNX
300 lines echoed: round trip median 1990 us, p99 2146 us
```

Your driver is moving data both ways through memory the device reads and writes by itself.

> **Checkpoint:** `hello from QNX` appears on the host and 300 lines come back. If
> `host-echo.py` waits forever, start it *before* the driver. A round trip near 2 ms, not
> 1 ms, is expected: `usleep(1000)` sleeps until a clock tick at least 1 ms away, about 2 ms
> with the 1 ms default tick.

## Step 3: interrupts as pulses

Polling has two costs you just measured: every byte waits up to a polling period, and the CPU
wakes up about 500 times a second even when nothing happens. A device signals that it has
used buffers by raising its **interrupt**. On QNX a driver does not need to write an interrupt
handler for that: the kernel can turn the interrupt into a **pulse** on a channel, and your
thread receives it like any other message. [`03_irq.c`](03_irq.c) includes `02_echo.c` and
replaces only `main()`:

```c
pci_device_read_irq(dev.hdl, &nirq, &irq);          /* which line the PCI server assigned */

int chid = ChannelCreate(_NTO_CHF_PRIVATE);
int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
SIGEV_PULSE_INIT(&ev, coid, 21, CODE_IRQ, 0);       /* the event: a pulse at priority 21 */
SIGEV_MAKE_UPDATEABLE(&ev);
MsgRegisterEvent(&ev, coid);                        /* QNX 8: register the event */
int id = InterruptAttachEvent(irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);

for (;;) {
    MsgReceivePulse(chid, &p, sizeof p, NULL);      /* sleeps until the device has news */
    (void)*dev.isr;                                 /* read the ISR register: acknowledges */
    echoed += service();                            /* the same function as step 2 */
    InterruptUnmask(irq, id);                       /* ready for the next one */
}
```

Four details, each of which cost us a bug while writing the full driver:

- **`MsgRegisterEvent()`.** QNX 8 lets a server refuse to deliver an event that its client did
  not register with `MsgRegisterEvent()`. In our tests the kernel delivered this interrupt pulse
  even unregistered, but the process manager does not: an unregistered death-notification
  event is accepted without error and then never delivered (we tried). Register every event.
- **`_NTO_INTR_FLAGS_TRK_MSK` and `InterruptUnmask(irq, id)`.** The kernel masks the line when
  it fires, so a level-triggered interrupt does not fire again and again before your thread runs.
  Unmask with the **id** that `InterruptAttachEvent()` returned. Forget it, and you get exactly
  one interrupt.
- **Read the ISR register.** For the legacy interrupt line, reading it is what tells the device
  you saw the interrupt and lets it lower the line.
- **The pulse has a priority** (21 here): the thread runs at that priority while it handles the
  interrupt, which is how QNX keeps interrupt work schedulable like any other work.

Run it the same way:

```
# terminal 2: ssh -p 2222 root@localhost /tmp/03_irq 6
device ready: 64 queues offered, using 0 (receive) and 1 (transmit)
interrupt 11 attached
300 buffers echoed, 318 interrupts in 6 s
# terminal 1: python3 host-echo.py 300
waiting for the driver...
from QNX: hello from QNX
300 lines echoed: round trip median 96 us, p99 257 us
```

And with **no traffic at all** for 5 seconds (no `host-echo.py`):

```
# /tmp/02_echo 5
0 buffers echoed, device checked 2108 times in 5 s
# /tmp/03_irq 5
0 buffers echoed, 1 interrupts in 5 s
```

| | Polling every 1 ms (step 2) | Interrupt as a pulse (step 3) |
|---|---|---|
| Round trip host → QNX → host, median | 1990 µs | **96 µs** |
| Round trip, p99 | 2146 µs | 257 µs |
| Wake-ups in 5 s with no traffic | 2108 | **1** (the greeting being sent) |

About 20 times faster, and asleep when there is nothing to do. The numbers come from QEMU on a
laptop; yours will differ, and the comparison between the columns is what matters.

> **Checkpoint:** `interrupt 11 attached`, about one interrupt per line, and a median round
> trip in the tens or low hundreds of microseconds. If you get `1 interrupts` *with* traffic and
> the echo still works slowly or not at all, the unmask is missing or uses the wrong id.

## What you built

A user-space PCI driver: it found its device through the PCI server, mapped its registers, gave
it DMA memory, followed its initialization protocol, and handled its interrupt as a message in
an ordinary loop. If it crashes, it is one process that dies; the kernel and every other driver
keep running. We tried it: `slay -s KILL 02_echo`, then `./03_irq` attached to the device again,
reset it and ran.

## Exercises

### Exercise 1: make it a file (30 min)

Make the driver a **resource manager**, so that `echo hi > /dev/vcon` sends to the host and
`cat /dev/vcon` prints what the host sends.

Hints:
- Use the dispatch framework: `resmgr_attach()` for the path, `pulse_attach()` for the interrupt
  (and `message_connect()` for a connection to your own channel to deliver it on), then one
  `dispatch_block()` / `dispatch_handler()` loop. The
  [watchdog codelab](https://github.com/23092-ctrl/qnx-maritime-supervisor/tree/main/codelab)
  shows that skeleton.
- `io_write`: `resmgr_msgread()` the client's bytes, `send()` them, `_IO_SET_WRITE_NBYTES()`.
- `io_read` with no data yet: do not reply. Remember `ctp->rcvid` (type **`rcvid_t`**: it is 64
  bits on QNX 8, and an `int` truncates it) and reply with `MsgReply()` from `service()` when
  data arrives. That is how a blocking `read()` works in a resource manager.

### Exercise 2: many ports, with names (30 min)

Accept the `MULTIPORT` feature (bit 1). The device then adds a **control** queue pair (queues 2
and 3) and announces each port with small messages: `{uint32_t id; uint16_t event, value}`
followed, for event 7, by the port's name. Reply `DEVICE_READY` (event 0) on queue 3 after
`DRIVER_OK`, and print the names. Start QEMU with
`-device virtserialport,bus=vser0.0,chardev=...,name=org.example.test` to get a named port.

### Both exercises, solved

[`src/console.c`](../src/console.c) in this repository is the full driver that does both:
`handle_ctrl()` (the control protocol), `publish_port()` (one `/dev/virtio-ports/<name>` per
port), `io_read()` / `wake_readers()` (blocked readers answered when data arrives),
`io_unblock()` (a signal interrupting a blocked `read()`), `io_notify()` (`select()`/`poll()`),
and receive flow control in `service_queues()`. With it, QEMU's guest agent protocol runs on
QNX and libvirt's `virsh` can manage a QNX guest: see the [README](../README.md).

## Troubleshooting

| Symptom | Fix |
|---|---|
| `qcc: command not found` after sourcing | Source `qnxsdp-env.sh` from **bash**, not zsh |
| The program dies at once with no message, or `Memory fault` | `ThreadCtl(_NTO_TCTL_IO)` failed or is missing; run as root |
| `no virtio-console device` | QEMU started without the device: use `run-qemu.sh` |
| `attach: ...` busy | Another driver owns it: stop it (`slay devc-virtio-console`) or the previous run |
| `host-echo.py` waits forever | Start it *before* the driver: QEMU drops guest output while nobody is connected |
| Step 3 echoes, but only by luck, or not at all; `interrupt 10 attached` | On our QNX 8.0 image, a device whose interrupt was routed to **IRQ 10** received none (IRQ 11 works; we did not find out why). `addr=0x4` in `run-qemu.sh` puts the device in slot 4, routed to IRQ 11 |
| `device does not offer VERSION_1` | A legacy device: keep `disable-legacy=on` |

## References

- [VIRTIO 1.2 specification](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html):
  2.7 (split virtqueues), 3.1 (initialization), 4.1 (PCI transport), 5.3 (console device).
- QNX 8.0 documentation: the PCI server and `libpci` (`pci_device_find()`, `pci_device_attach()`),
  `mmap_device_memory()`, `mem_offset64()`, `InterruptAttachEvent()`, `MsgRegisterEvent()`, and
  *Writing a Resource Manager*.
