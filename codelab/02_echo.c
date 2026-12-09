/*
 * Step 2: drive the device by hand. Reset it, agree on features, give it two virtqueues in DMA
 * memory (port 0's receive and transmit queues), and echo back, upper-cased, every line the host
 * sends. The device is checked every millisecond (polling); step 3 replaces that with interrupts.
 */
#include <ctype.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "codelab.h"

#define QSIZE 8     /* descriptors per queue (a power of 2, at most what the device offers) */
#define BUFSZ 256   /* one buffer per descriptor */

/* A split virtqueue (VIRTIO 1.2, 2.7): three tables shared with the device. */
struct desc { uint64_t addr; uint32_t len; uint16_t flags, next; };       /* our buffers */
struct avail { uint16_t flags, idx, ring[QSIZE]; };                       /* we -> device */
struct used { uint16_t flags, idx; struct { uint32_t id, len; } ring[QSIZE]; }; /* device -> we */

typedef struct {
	uint16_t index;
	struct desc *desc;
	struct avail *avail;
	volatile struct used *used;
	uint8_t *buf;            /* QSIZE buffers of BUFSZ bytes */
	uint16_t seen;           /* used entries already handled */
	volatile uint16_t *kick; /* writing the queue index here tells the device to look */
} vq;

static vdev dev;
#define C8(o) (*(volatile uint8_t *)(dev.common + (o)))
#define C16(o) (*(volatile uint16_t *)(dev.common + (o)))
#define C32(o) (*(volatile uint32_t *)(dev.common + (o)))
#define C64(o, v) (C32(o) = (uint32_t)(v), C32((o) + 4) = (uint32_t)((uint64_t)(v) >> 32))

static int setup_queue(vq *q, uint16_t index)
{
	uint64_t rings, bufs;
	uint8_t *r = dma_alloc(4096, &rings);
	q->buf = dma_alloc(QSIZE * BUFSZ, &bufs);
	if (!r || !q->buf)
		return -1;
	q->index = index;
	q->desc = (struct desc *)r;
	q->avail = (struct avail *)(r + 1024);
	q->used = (volatile struct used *)(r + 2048);
	for (int i = 0; i < QSIZE; i++)
		q->desc[i].addr = bufs + (uint64_t)i * BUFSZ; /* the device sees physical addresses */

	C16(Q_SELECT) = index;                  /* the registers below now refer to this queue */
	if (C16(Q_SIZE) < QSIZE)
		return -1;
	C16(Q_SIZE) = QSIZE;
	C64(Q_DESC, rings);
	C64(Q_DRIVER, rings + 1024);
	C64(Q_DEVICE, rings + 2048);
	C16(Q_MSIX) = 0xffff;                   /* no MSI-X vector: the legacy interrupt line */
	q->kick = (volatile uint16_t *)(dev.notify + C16(Q_NOTIFY_OFF) * dev.notify_mult);
	C16(Q_ENABLE) = 1;
	return 0;
}

/* Hands buffer `id` to the device: its number in the next avail slot, then the new index. */
static void offer(vq *q, uint16_t id, uint32_t len, uint16_t flags)
{
	q->desc[id].len = len;
	q->desc[id].flags = flags;
	q->avail->ring[q->avail->idx % QSIZE] = id;
	__sync_synchronize();                   /* the device must see the entry before the index */
	q->avail->idx++;
	__sync_synchronize();
	*q->kick = q->index;
}

static vq rx, tx;
static int tx_next;

static void send(const void *data, size_t len)
{
	while ((uint16_t)(tx.avail->idx - tx.used->idx) >= QSIZE) /* all buffers still with the device */
		usleep(100);
	uint16_t id = (uint16_t)(tx_next++ % QSIZE);
	memcpy(tx.buf + id * BUFSZ, data, len);
	offer(&tx, id, (uint32_t)len, 0);
}

/* Everything the device has put in the used ring of rx since last time: echo it, give the
 * buffer back. Returns how many buffers it handled. */
static int service(void)
{
	int n = 0;
	while (rx.seen != rx.used->idx) {
		__sync_synchronize();
		uint32_t id = rx.used->ring[rx.seen % QSIZE].id, len = rx.used->ring[rx.seen % QSIZE].len;
		rx.seen++;
		char *p = (char *)rx.buf + id * BUFSZ;
		for (uint32_t i = 0; i < len; i++)
			p[i] = (char)toupper((unsigned char)p[i]);
		send(p, len);
		offer(&rx, (uint16_t)id, BUFSZ, 2 /* WRITE: the device writes into it */);
		n++;
	}
	return n;
}

static int start(void)
{
	if (map_device(&dev) == -1)
		return -1;
	/* Initialization sequence (VIRTIO 1.2, 3.1.1). */
	C8(STATUS) = 0;                         /* reset */
	while (C8(STATUS))
		;
	C8(STATUS) = 1 | 2;                     /* ACKNOWLEDGE: found it; DRIVER: we can drive it */
	C32(DFSELECT) = 1;
	if (!(C32(DF) & 1)) {                   /* feature bit 32, VERSION_1: a modern device */
		fprintf(stderr, "device does not offer VERSION_1\n");
		return -1;
	}
	C32(GFSELECT) = 0;
	C32(GF) = 0;                            /* no feature bits 0-31: one port, no MULTIPORT */
	C32(GFSELECT) = 1;
	C32(GF) = 1;                            /* VERSION_1 */
	C8(STATUS) = C8(STATUS) | 8;            /* FEATURES_OK ... */
	if (!(C8(STATUS) & 8)) {                /* ... unless the device refuses our choice */
		fprintf(stderr, "features refused\n");
		return -1;
	}
	C16(CFG_MSIX) = 0xffff;
	if (setup_queue(&rx, 0) == -1 || setup_queue(&tx, 1) == -1) {
		fprintf(stderr, "queue setup failed\n");
		return -1;
	}
	C8(STATUS) = C8(STATUS) | 4;            /* DRIVER_OK: the device is live */
	for (uint16_t i = 0; i < QSIZE; i++)    /* empty buffers for the device to fill */
		offer(&rx, i, BUFSZ, 2);
	printf("device ready: %u queues offered, using 0 (receive) and 1 (transmit)\n", C16(NUM_QUEUES));
	const char hello[] = "hello from QNX\n";
	send(hello, sizeof hello - 1);
	return 0;
}

#ifndef STEP3
int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	if (start() == -1)
		return 1;
	unsigned long checks = 0, echoed = 0;
	time_t end = time(NULL) + seconds;
	while (time(NULL) < end) {
		echoed += service();
		checks++;
		usleep(1000);                   /* poll every millisecond */
	}
	printf("%lu buffers echoed, device checked %lu times in %d s\n", echoed, checks, seconds);
	return 0;
}
#endif
