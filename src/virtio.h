/*
 * Minimal virtio 1.x over PCI ("modern" transport) and split virtqueues, for QNX 8.0.
 * Specification: Virtual I/O Device (VIRTIO) Version 1.2, sections 2.7 (split virtqueues),
 * 3.1 (device initialization) and 4.1 (PCI transport).
 */
#ifndef VIRTIO_H
#define VIRTIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pci/pci.h>

/* Device status bits (2.1). */
#define VIRTIO_STATUS_ACKNOWLEDGE 1
#define VIRTIO_STATUS_DRIVER 2
#define VIRTIO_STATUS_DRIVER_OK 4
#define VIRTIO_STATUS_FEATURES_OK 8
#define VIRTIO_STATUS_FAILED 128

#define VIRTIO_F_VERSION_1 32

#define VQ_SIZE 32      /* descriptors per queue we use (the device may offer more) */
#define VQ_BUF_SIZE 4096 /* one buffer per descriptor */

/* Split virtqueue (2.7): descriptor table, driver (avail) ring, device (used) ring. */
struct vq_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};
#define VQ_DESC_F_WRITE 2 /* buffer is written by the device */

struct vq_avail {
	uint16_t flags;
	uint16_t idx;
	uint16_t ring[VQ_SIZE];
};

struct vq_used_elem {
	uint32_t id;
	uint32_t len;
};

struct vq_used {
	uint16_t flags;
	uint16_t idx;
	struct vq_used_elem ring[VQ_SIZE];
};

typedef struct {
	uint16_t index;           /* queue number on the device */
	bool enabled;
	struct vq_desc *desc;
	struct vq_avail *avail;
	volatile struct vq_used *used;
	uint8_t *bufs;            /* VQ_SIZE buffers of VQ_BUF_SIZE, one per descriptor */
	uint64_t bufs_phys;
	uint16_t last_used;       /* next used entry to consume */
	uint16_t free[VQ_SIZE];   /* free descriptor ids (transmit queues) */
	int n_free;
	volatile uint16_t *notify; /* where to write the queue index to kick it */
} virtq_t;

typedef struct {
	pci_bdf_t bdf;
	pci_devhdl_t hdl;
	volatile uint8_t *common;
	volatile uint8_t *isr;
	volatile uint8_t *devcfg;
	volatile uint8_t *notify_base;
	uint32_t notify_mult;
	pci_irq_t irq;            /* -1 if none */
	uint64_t features;        /* negotiated */
	bool try_msix;            /* set by the caller before vdev_open() */
	bool msix;                /* interrupts via MSI-X vector 0, else INTx */
	char msix_why[96];        /* why MSI-X was not used */
	int msix_vectors;         /* vectors the PCI server allocated */
	int vector_refused;       /* queues whose MSI-X vector the device refused */
} vdev_t;

/* Finds the n-th device with this device id, attaches to it and maps its virtio structures. */
int vdev_open(vdev_t *d, pci_did_t did, unsigned n);
/* Reset, ACKNOWLEDGE|DRIVER, negotiate `wanted` (VERSION_1 is required), FEATURES_OK. */
int vdev_negotiate(vdev_t *d, uint64_t wanted);
/* Allocates and enables queue `index`. Must be called before vdev_driver_ok(). */
int vq_setup(vdev_t *d, virtq_t *q, uint16_t index);
void vdev_driver_ok(vdev_t *d);
uint16_t vdev_num_queues(vdev_t *d);
uint8_t vdev_isr(vdev_t *d); /* reading acknowledges the interrupt */

/* Receive queues: (re)post buffer `id` as device-writable. */
void vq_post_rx(virtq_t *q, uint16_t id);
/* Transmit queues: copy `len` bytes into a free buffer and post it; -1 if no buffer is free. */
int vq_send(virtq_t *q, const void *data, size_t len);
/* Next completed buffer without consuming it: its id and *len, or -1 if none. */
int vq_peek_used(virtq_t *q, uint32_t *len);
/* Next completed buffer: returns its id and sets *len, or -1 if none. Transmit queues return
 * the descriptor to the free list. */
int vq_next_used(virtq_t *q, uint32_t *len, bool is_tx);
void vq_kick(virtq_t *q);

#endif
