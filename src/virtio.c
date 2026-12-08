/*
 * virtio 1.x PCI transport and split virtqueues on QNX 8.0: libpci to find and attach the
 * device, mmap_device_memory() for its registers, physically contiguous memory (MAP_PHYS) for
 * the rings and buffers the device reads and writes by DMA.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>

#include <stdlib.h>
#include <pci/cap_msix.h>

#include "virtio.h"

#define VIRTIO_VID 0x1af4
#define PCI_CAP_VENDOR 0x09
#define PCI_CMD_MEM 0x0002
#define PCI_CMD_MASTER 0x0004
#define PCI_CMD_INTX_OFF 0x0400

/* virtio_pci_cap cfg_type (4.1.4). */
enum { CAP_COMMON = 1, CAP_NOTIFY = 2, CAP_ISR = 3, CAP_DEVICE = 4 };

/* struct virtio_pci_common_cfg offsets (4.1.4.3). */
enum {
	C_DFSELECT = 0, C_DF = 4, C_GFSELECT = 8, C_GF = 12, C_MSIX = 16, C_NUMQ = 18,
	C_STATUS = 20, C_QSELECT = 22, C_QSIZE = 24, C_QMSIX = 26, C_QENABLE = 28,
	C_QNOTIFYOFF = 30, C_QDESC = 32, C_QDRIVER = 40, C_QDEVICE = 48,
};
#define NO_VECTOR 0xFFFF

#define R8(o) (*(volatile uint8_t *)(d->common + (o)))
#define R16(o) (*(volatile uint16_t *)(d->common + (o)))
#define R32(o) (*(volatile uint32_t *)(d->common + (o)))

static void w64(vdev_t *d, unsigned off, uint64_t v)
{
	R32(off) = (uint32_t)v;
	R32(off + 4) = (uint32_t)(v >> 32);
}

/* Physically contiguous, uncached memory the device can reach by DMA. */
static void *dma_alloc(size_t len, uint64_t *phys)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, MAP_PHYS | MAP_ANON | MAP_SHARED, NOFD, 0);
	if (p == MAP_FAILED)
		return NULL;
	off64_t off;
	if (mem_offset64(p, NOFD, len, &off, NULL) == -1) {
		munmap(p, len);
		return NULL;
	}
	memset(p, 0, len);
	*phys = (uint64_t)off;
	return p;
}

int vdev_open(vdev_t *d, pci_did_t did, unsigned n)
{
	bool try_msix = d->try_msix;
	memset(d, 0, sizeof *d);
	d->try_msix = try_msix;
	d->irq = -1;
	/* The x86 PCI hardware module reads configuration space with in/out instructions. */
	if (ThreadCtl(_NTO_TCTL_IO, 0) == -1)
		return -1;
	/* libpci loads its capability modules (MSI-X, ...) from here; mkqnximage puts them in the IFS. */
	setenv("PCI_CAP_MODULE_DIR", "/proc/boot", 0);
	d->bdf = pci_device_find(n, VIRTIO_VID, did, PCI_CCODE_ANY);
	if (d->bdf == PCI_BDF_NONE) {
		errno = ENODEV;
		return -1;
	}
	pci_err_t err;
	d->hdl = pci_device_attach(d->bdf, pci_attachFlags_e_OWNER, &err);
	if (!d->hdl) {
		fprintf(stderr, "pci_device_attach: %s\n", pci_strerror(err));
		errno = EBUSY;
		return -1;
	}
	pci_ba_t ba[7];
	int_t nba = 7;
	if (pci_device_read_ba(d->hdl, &nba, ba, pci_reqType_e_UNSPECIFIED) != PCI_ERR_OK)
		return -1;

	/* virtio's structures are found through vendor-specific capabilities (4.1.4). */
	uint8_t ptr = 0;
	pci_device_cfg_rd8(d->bdf, 0x34, &ptr);
	for (int guard = 0; ptr && guard < 48; guard++) {
		uint8_t id, next, type, bar;
		uint32_t off, len;
		pci_device_cfg_rd8(d->bdf, ptr, &id);
		pci_device_cfg_rd8(d->bdf, ptr + 1, &next);
		if (id == PCI_CAP_VENDOR) {
			pci_device_cfg_rd8(d->bdf, ptr + 3, &type);
			pci_device_cfg_rd8(d->bdf, ptr + 4, &bar);
			pci_device_cfg_rd32(d->bdf, ptr + 8, &off);
			pci_device_cfg_rd32(d->bdf, ptr + 12, &len);
			if (type == CAP_NOTIFY)
				pci_device_cfg_rd32(d->bdf, ptr + 16, &d->notify_mult);
			for (int i = 0; i < nba; i++) {
				if (ba[i].bar_num != bar || ba[i].type != pci_asType_e_MEM || !len)
					continue;
				void *p = mmap_device_memory(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
							     ba[i].addr + off);
				if (p == MAP_FAILED)
					return -1;
				switch (type) {
				case CAP_COMMON: d->common = p; break;
				case CAP_NOTIFY: d->notify_base = p; break;
				case CAP_ISR: d->isr = p; break;
				case CAP_DEVICE: d->devcfg = p; break;
				default: munmap_device_memory(p, len); break;
				}
			}
		}
		ptr = next;
	}
	if (!d->common || !d->notify_base || !d->isr) {
		errno = ENOTSUP;
		return -1;
	}

	/* Memory decoding and bus mastering on, legacy INTx interrupts allowed. */
	pci_cmd_t cmd;
	pci_device_read_cmd(d->bdf, &cmd);
	cmd = (pci_cmd_t)((cmd | PCI_CMD_MEM | PCI_CMD_MASTER) & ~PCI_CMD_INTX_OFF);
	pci_device_write_cmd(d->hdl, cmd, NULL);

	/* Interrupts: one MSI-X vector for every queue if the device has MSI-X (no shared line,
	 * as Linux's virtio drivers do), else the legacy INTx line. */
	int_t msix = d->try_msix ? pci_device_find_capid(d->bdf, 0x11) : -1;
	pci_cap_t cap = NULL;
	pci_err_t e = PCI_ERR_OK;
	const char *step = d->try_msix ? "no MSI-X capability" : "off";
	if (msix >= 0 && (step = "read_cap", e = pci_device_read_cap(d->bdf, &cap, (uint_t)msix)) == PCI_ERR_OK &&
	    (step = "cap_enable", e = pci_device_cfg_cap_enable(d->hdl, pci_reqType_e_MANDATORY, cap)) == PCI_ERR_OK) {
		int_t n = 64;
		pci_irq_t irqs[64];
		step = "read_irq";
		if ((e = pci_device_read_irq(d->hdl, &n, irqs)) == PCI_ERR_OK && n > 0) {
			d->irq = irqs[0]; /* every queue is told to use vector 0 */
			d->msix_vectors = n;
			d->msix = true;
			cap_msix_unmask_irq_all(d->hdl, cap);
			return 0;
		}
	}
	if (d->try_msix)
		snprintf(d->msix_why, sizeof d->msix_why, "%s: %s", step, msix >= 0 ? pci_strerror(e) : "absent");
	else
		snprintf(d->msix_why, sizeof d->msix_why, "off, -x to try it");

	int_t nirq = 1;
	pci_irq_t irq;
	if (pci_device_read_irq(d->hdl, &nirq, &irq) == PCI_ERR_OK && nirq > 0)
		d->irq = irq;
	return 0;
}

int vdev_negotiate(vdev_t *d, uint64_t wanted)
{
	R8(C_STATUS) = 0; /* reset */
	while (R8(C_STATUS) != 0)
		;
	R8(C_STATUS) = VIRTIO_STATUS_ACKNOWLEDGE;
	R8(C_STATUS) = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
	uint64_t offered = 0;
	for (uint32_t sel = 0; sel < 2; sel++) {
		R32(C_DFSELECT) = sel;
		offered |= (uint64_t)R32(C_DF) << (32 * sel);
	}
	d->features = offered & (wanted | (1ull << VIRTIO_F_VERSION_1));
	if (!(d->features & (1ull << VIRTIO_F_VERSION_1))) {
		R8(C_STATUS) = VIRTIO_STATUS_FAILED;
		errno = ENOTSUP;
		return -1;
	}
	for (uint32_t sel = 0; sel < 2; sel++) {
		R32(C_GFSELECT) = sel;
		R32(C_GF) = (uint32_t)(d->features >> (32 * sel));
	}
	R8(C_STATUS) = R8(C_STATUS) | VIRTIO_STATUS_FEATURES_OK;
	if (!(R8(C_STATUS) & VIRTIO_STATUS_FEATURES_OK)) {
		R8(C_STATUS) = VIRTIO_STATUS_FAILED;
		errno = ENOTSUP;
		return -1;
	}
	R16(C_MSIX) = NO_VECTOR; /* no MSI-X: interrupts arrive as INTx */
	return 0;
}

uint16_t vdev_num_queues(vdev_t *d) { return R16(C_NUMQ); }

int vq_setup(vdev_t *d, virtq_t *q, uint16_t index)
{
	memset(q, 0, sizeof *q);
	q->index = index;
	R16(C_QSELECT) = index;
	uint16_t max = R16(C_QSIZE);
	if (max == 0) {
		errno = ENOENT;
		return -1;
	}
	if (max < VQ_SIZE) {
		errno = ENOTSUP;
		return -1;
	}
	R16(C_QSIZE) = VQ_SIZE;

	/* Rings: descriptors (16-byte aligned), then the avail ring, then the used ring on its
	 * own page (4-byte alignment would do; a page keeps it simple). */
	uint64_t rphys;
	uint8_t *rings = dma_alloc(8192, &rphys);
	uint64_t bphys;
	q->bufs = dma_alloc((size_t)VQ_SIZE * VQ_BUF_SIZE, &bphys);
	if (!rings || !q->bufs)
		return -1;
	q->bufs_phys = bphys;
	q->desc = (struct vq_desc *)rings;
	q->avail = (struct vq_avail *)(rings + sizeof(struct vq_desc) * VQ_SIZE);
	q->used = (volatile struct vq_used *)(rings + 4096);
	for (uint16_t i = 0; i < VQ_SIZE; i++) {
		q->desc[i].addr = bphys + (uint64_t)i * VQ_BUF_SIZE;
		q->free[i] = i;
	}
	q->n_free = VQ_SIZE;

	w64(d, C_QDESC, rphys);
	w64(d, C_QDRIVER, rphys + sizeof(struct vq_desc) * VQ_SIZE);
	w64(d, C_QDEVICE, rphys + 4096);
	R16(C_QMSIX) = d->msix ? 0 : NO_VECTOR; /* every queue signals MSI-X vector 0 */
	if (d->msix && R16(C_QMSIX) != 0) /* the device refuses a vector by reading back NO_VECTOR */
		d->vector_refused++;
	q->notify = (volatile uint16_t *)(d->notify_base + (uint32_t)R16(C_QNOTIFYOFF) * d->notify_mult);
	R16(C_QENABLE) = 1;
	q->enabled = true;
	return 0;
}

void vdev_driver_ok(vdev_t *d) { R8(C_STATUS) = R8(C_STATUS) | VIRTIO_STATUS_DRIVER_OK; }

uint8_t vdev_isr(vdev_t *d) { return *d->isr; }

static void publish(virtq_t *q, uint16_t id)
{
	q->avail->ring[q->avail->idx % VQ_SIZE] = id;
	__sync_synchronize(); /* the descriptor and ring entry before the index (2.7.13) */
	q->avail->idx++;
	__sync_synchronize();
}

void vq_post_rx(virtq_t *q, uint16_t id)
{
	q->desc[id].len = VQ_BUF_SIZE;
	q->desc[id].flags = VQ_DESC_F_WRITE;
	q->desc[id].next = 0;
	publish(q, id);
}

int vq_send(virtq_t *q, const void *data, size_t len)
{
	if (q->n_free == 0 || len > VQ_BUF_SIZE)
		return -1;
	uint16_t id = q->free[--q->n_free];
	memcpy(q->bufs + (size_t)id * VQ_BUF_SIZE, data, len);
	q->desc[id].len = (uint32_t)len;
	q->desc[id].flags = 0;
	q->desc[id].next = 0;
	publish(q, id);
	return id;
}

int vq_peek_used(virtq_t *q, uint32_t *len)
{
	if (!q->enabled || q->last_used == q->used->idx)
		return -1;
	__sync_synchronize();
	struct vq_used_elem e = q->used->ring[q->last_used % VQ_SIZE];
	if (len)
		*len = e.len;
	return e.id < VQ_SIZE ? (int)e.id : -1;
}

int vq_next_used(virtq_t *q, uint32_t *len, bool is_tx)
{
	if (!q->enabled || q->last_used == q->used->idx)
		return -1;
	__sync_synchronize(); /* read the entry after seeing the index */
	struct vq_used_elem e = q->used->ring[q->last_used % VQ_SIZE];
	q->last_used++;
	if (e.id >= VQ_SIZE)
		return -1;
	if (len)
		*len = e.len;
	if (is_tx)
		q->free[q->n_free++] = (uint16_t)e.id;
	return (int)e.id;
}

void vq_kick(virtq_t *q)
{
	if (q->enabled)
		*q->notify = q->index;
}
