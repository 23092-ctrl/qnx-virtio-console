/*
 * Shared by steps 2 and 3: find the virtio-console device and map its registers (what step 1
 * explains), and allocate memory the device can reach by DMA.
 */
#ifndef CODELAB_H
#define CODELAB_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <pci/pci.h>

#define VIRTIO_VENDOR 0x1af4
#define VIRTIO_CONSOLE 0x1043 /* virtio 1.x ("modern") console device */

/* Offsets in the common configuration structure (VIRTIO 1.2, 4.1.4.3). */
enum {
	DFSELECT = 0, DF = 4, GFSELECT = 8, GF = 12, CFG_MSIX = 16, NUM_QUEUES = 18, STATUS = 20,
	Q_SELECT = 22, Q_SIZE = 24, Q_MSIX = 26, Q_ENABLE = 28, Q_NOTIFY_OFF = 30,
	Q_DESC = 32, Q_DRIVER = 40, Q_DEVICE = 48,
};

typedef struct {
	pci_bdf_t bdf;
	pci_devhdl_t hdl;
	volatile uint8_t *common; /* common configuration */
	volatile uint8_t *notify; /* where queues are kicked */
	uint32_t notify_mult;
	volatile uint8_t *isr;    /* interrupt status; reading it acknowledges */
} vdev;

/* Finds the device, takes ownership of it and maps the structures its virtio capabilities
 * point to. Returns 0 or -1. */
static inline int map_device(vdev *d)
{
	memset(d, 0, sizeof *d);
	if (ThreadCtl(_NTO_TCTL_IO, 0) == -1) /* PCI config reads use in/out on x86 */
		return perror("ThreadCtl"), -1;
	d->bdf = pci_device_find(0, VIRTIO_VENDOR, VIRTIO_CONSOLE, PCI_CCODE_ANY);
	if (d->bdf == PCI_BDF_NONE)
		return fprintf(stderr, "no virtio-console device\n"), -1;
	pci_err_t err;
	d->hdl = pci_device_attach(d->bdf, pci_attachFlags_e_OWNER, &err);
	if (!d->hdl)
		return fprintf(stderr, "attach: %s\n", pci_strerror(err)), -1;
	pci_ba_t ba[7];
	int_t nba = 7;
	pci_device_read_ba(d->hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);

	uint8_t ptr;
	pci_device_cfg_rd8(d->bdf, 0x34, &ptr);
	while (ptr) {
		uint8_t id, next, type, bar;
		uint32_t off, len;
		pci_device_cfg_rd8(d->bdf, ptr, &id);
		pci_device_cfg_rd8(d->bdf, ptr + 1, &next);
		if (id == 0x09) { /* vendor-specific: a virtio structure */
			pci_device_cfg_rd8(d->bdf, ptr + 3, &type);
			pci_device_cfg_rd8(d->bdf, ptr + 4, &bar);
			pci_device_cfg_rd32(d->bdf, ptr + 8, &off);
			pci_device_cfg_rd32(d->bdf, ptr + 12, &len);
			if (type == 2)
				pci_device_cfg_rd32(d->bdf, ptr + 16, &d->notify_mult);
			for (int i = 0; i < nba; i++) {
				if (ba[i].bar_num != bar || ba[i].type != pci_asType_e_MEM || type > 3)
					continue;
				void *p = mmap_device_memory(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
							     ba[i].addr + off);
				if (p == MAP_FAILED)
					return perror("mmap_device_memory"), -1;
				if (type == 1) d->common = p;
				if (type == 2) d->notify = p;
				if (type == 3) d->isr = p;
			}
		}
		ptr = next;
	}
	if (!d->common || !d->notify || !d->isr)
		return fprintf(stderr, "virtio structures not found\n"), -1;

	/* Memory decoding and bus mastering (DMA) on, legacy interrupt line allowed. */
	pci_cmd_t cmd;
	pci_device_read_cmd(d->bdf, &cmd);
	pci_device_write_cmd(d->hdl, (pci_cmd_t)((cmd | 0x6) & ~0x400), NULL);
	return 0;
}

/* Physically contiguous, uncached memory, and its physical address for the device. */
static inline void *dma_alloc(size_t len, uint64_t *phys)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE,
		       MAP_PHYS | MAP_ANON | MAP_SHARED, NOFD, 0);
	off64_t off;
	if (p == MAP_FAILED || mem_offset64(p, NOFD, len, &off, NULL) == -1)
		return NULL;
	memset(p, 0, len);
	*phys = (uint64_t)off;
	return p;
}

#endif
