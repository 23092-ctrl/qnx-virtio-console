/*
 * devc-virtio-console: a virtio-console (virtio-serial) driver for QNX 8.0.
 *
 * Every port the host defines appears as /dev/virtio-ports/<name> (as on Linux), with
 * blocking and non-blocking read(), write(), select()/poll() and open/close reported to the
 * host. One thread, one dispatch loop: client messages, and the device interrupt delivered as
 * a pulse (InterruptAttachEvent), plus a slow timer pulse in case no interrupt is available.
 *
 *   devc-virtio-console [-v] [-x] [-d device-index]      (-x: try MSI-X instead of INTx)
 *
 * Protocol: VIRTIO 1.2, 5.3 Console Device (multiport). Queues: 0/1 port 0 receive/transmit,
 * 2/3 control receive/transmit, then 4+2(n-1) / 5+2(n-1) for port n >= 1.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "virtio.h"

#define F_MULTIPORT 1
#define MAX_PORTS 8
#define RXBUF (256 * 1024) /* per-port receive ring */
#define READ_MAX 65536       /* most bytes one read() returns */
#define MAX_WAIT 8  /* blocked readers per port */

/* Control message events (5.3.6.2). */
enum {
	EV_DEVICE_READY = 0, EV_DEVICE_ADD = 1, EV_DEVICE_REMOVE = 2, EV_PORT_READY = 3,
	EV_CONSOLE_PORT = 4, EV_RESIZE = 5, EV_PORT_OPEN = 6, EV_PORT_NAME = 7,
};

struct ctrl {
	uint32_t id;
	uint16_t event;
	uint16_t value;
} __attribute__((packed));

typedef struct {
	rcvid_t rcvid; /* 64-bit on QNX 8: an int would truncate it */
	size_t nbytes;
} waiter_t;

typedef struct port {
	bool present, host_open;
	int id;
	char name[64];
	virtq_t rx, tx;
	uint8_t ring[RXBUF];
	size_t head, count;     /* received bytes not yet read */
	unsigned opens;         /* open file descriptors in the guest */
	waiter_t waiting[MAX_WAIT];
	int n_waiting;
	iofunc_attr_t attr;
	iofunc_notify_t notify[3];
	int link_id;            /* resmgr_attach id of /dev/virtio-ports/<name> */
	uint64_t rx_bytes, tx_bytes;
} port_t;

static vdev_t dev;
static virtq_t ctrl_rx, ctrl_tx;
static port_t ports[MAX_PORTS];
static int n_queues;
static dispatch_t *dpp;
static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static int verbose;
static unsigned interrupts;
static pci_did_t device_id;
static int irq_id = -1; /* from InterruptAttachEvent(), needed to unmask */
/* One set of message limits for every path on this dispatch: resmgr_attach() refuses a
 * different set once the first path is attached. */
static resmgr_attr_t rattr = {.nparts_max = 2, .msg_max_size = 8192};

static void logv(const char *fmt, ...)
{
	if (!verbose)
		return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static port_t *port_of_attr(iofunc_attr_t *a)
{
	for (int i = 0; i < MAX_PORTS; i++)
		if (&ports[i].attr == a)
			return &ports[i];
	return NULL;
}

/* ---- control queue ---------------------------------------------------------------------- */

static void send_ctrl(uint32_t id, uint16_t event, uint16_t value)
{
	struct ctrl c = {id, event, value};
	uint32_t len;
	while (vq_next_used(&ctrl_tx, &len, true) >= 0)
		; /* reclaim finished control messages */
	if (vq_send(&ctrl_tx, &c, sizeof c) >= 0)
		vq_kick(&ctrl_tx);
	logv("-> control port %u event %u value %u", id, event, value);
}

static void publish_port(port_t *p)
{
	if (p->link_id > 0 || !p->name[0])
		return;
	char path[96];
	snprintf(path, sizeof path, "/dev/virtio-ports/%s", p->name);
	iofunc_attr_init(&p->attr, S_IFCHR | 0660, NULL, NULL);
	IOFUNC_NOTIFY_INIT(p->notify);
	p->link_id = resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &p->attr);
	if (p->link_id == -1)
		fprintf(stderr, "devc-virtio-console: cannot attach %s: %s\n", path, strerror(errno));
	else
		printf("devc-virtio-console: port %d \"%s\" -> %s\n", p->id, p->name, path);
}

static void handle_ctrl(const uint8_t *buf, uint32_t len)
{
	if (len < sizeof(struct ctrl))
		return;
	struct ctrl c;
	memcpy(&c, buf, sizeof c);
	logv("<- control port %u event %u value %u", c.id, c.event, c.value);
	if (c.id >= MAX_PORTS && c.event != EV_DEVICE_READY)
		return;
	port_t *p = &ports[c.id < MAX_PORTS ? c.id : 0];
	switch (c.event) {
	case EV_DEVICE_ADD:
		/* The port's queues were set up before DRIVER_OK; give the receive side its buffers. */
		if (!p->rx.enabled) {
			send_ctrl(c.id, EV_PORT_READY, 0);
			break;
		}
		p->present = true;
		p->id = (int)c.id;
		for (uint16_t i = 0; i < VQ_SIZE; i++)
			vq_post_rx(&p->rx, i);
		vq_kick(&p->rx);
		send_ctrl(c.id, EV_PORT_READY, 1);
		break;
	case EV_DEVICE_REMOVE:
		p->present = false;
		break;
	case EV_PORT_NAME: {
		size_t n = len - sizeof(struct ctrl);
		if (n >= sizeof p->name)
			n = sizeof p->name - 1;
		memcpy(p->name, buf + sizeof(struct ctrl), n);
		p->name[n] = '\0';
		for (char *s = p->name; *s; s++)
			if (*s == '/')
				*s = '_';
		publish_port(p);
		break;
	}
	case EV_PORT_OPEN:
		p->host_open = c.value != 0;
		printf("devc-virtio-console: host %s port \"%s\"\n", p->host_open ? "opened" : "closed", p->name);
		break;
	case EV_CONSOLE_PORT:
	case EV_RESIZE:
	default:
		break;
	}
}

/* ---- data path -------------------------------------------------------------------------- */

static size_t ring_take(port_t *p, uint8_t *out, size_t n)
{
	if (n > p->count)
		n = p->count;
	for (size_t i = 0; i < n; i++)
		out[i] = p->ring[(p->head + i) % RXBUF];
	p->head = (p->head + n) % RXBUF;
	p->count -= n;
	return n;
}

/* Hand received data to blocked readers, then wake select()/poll() clients. */
static void wake_readers(port_t *p)
{
	while (p->n_waiting > 0 && p->count > 0) {
		waiter_t w = p->waiting[0];
		memmove(p->waiting, p->waiting + 1, (size_t)--p->n_waiting * sizeof *p->waiting);
		static uint8_t tmp[READ_MAX];
		size_t n = ring_take(p, tmp, w.nbytes < sizeof tmp ? w.nbytes : sizeof tmp);
		MsgReply(w.rcvid, (long)n, tmp, n);
	}
	if (p->count > 0 && IOFUNC_NOTIFY_INPUT_CHECK(p->notify, p->count, 0))
		iofunc_notify_trigger(p->notify, (int)p->count, IOFUNC_NOTIFY_INPUT);
}

/* Drains every used ring: control messages, received data, finished transmissions. */
static void service_queues(void)
{
	uint32_t len;
	int id;
	while ((id = vq_next_used(&ctrl_rx, &len, false)) >= 0) {
		handle_ctrl(ctrl_rx.bufs + (size_t)id * VQ_BUF_SIZE, len);
		vq_post_rx(&ctrl_rx, (uint16_t)id);
		vq_kick(&ctrl_rx);
	}
	for (int i = 0; i < MAX_PORTS; i++) {
		port_t *p = &ports[i];
		if (!p->present)
			continue;
		bool got = true;
		while (got) { /* waking readers frees room: take more until nothing moves */
		got = false;
		/* Flow control: take a buffer from the device only when the ring has room for all of
		 * it. Otherwise it stays with the device, which stops sending until a reader drains
		 * the ring (io_read calls service_queues again). */
		while ((id = vq_peek_used(&p->rx, &len)) >= 0 && p->count + len <= RXBUF) {
			vq_next_used(&p->rx, &len, false);
			const uint8_t *b = p->rx.bufs + (size_t)id * VQ_BUF_SIZE;
			for (uint32_t k = 0; k < len && p->count < RXBUF; k++) {
				p->ring[(p->head + p->count) % RXBUF] = b[k];
				p->count++;
			}
			p->rx_bytes += len;
			vq_post_rx(&p->rx, (uint16_t)id);
			got = true;
		}
		if (got) {
			vq_kick(&p->rx);
			size_t before = p->count;
			wake_readers(p);
			got = p->count < before; /* readers took data: there may be room now */
		}
		}
		while (vq_next_used(&p->tx, &len, true) >= 0)
			;
	}
}

static int on_irq(message_context_t *ctp, int code, unsigned flags, void *handle)
{
	(void)ctp, (void)code, (void)flags, (void)handle;
	interrupts++;
	if (!dev.msix)
		vdev_isr(&dev); /* INTx: reading the ISR status acknowledges the interrupt */
	service_queues();
	InterruptUnmask(dev.irq, irq_id); /* the kernel masked it when it fired (TRK_MSK) */
	return 0;
}

static int on_timer(message_context_t *ctp, int code, unsigned flags, void *handle)
{
	(void)ctp, (void)code, (void)flags, (void)handle;
	service_queues(); /* safety net if an interrupt was missed */
	return 0;
}

/* ---- resource manager ------------------------------------------------------------------- */

static int io_open(resmgr_context_t *ctp, io_open_t *msg, RESMGR_HANDLE_T *handle, void *extra)
{
	port_t *p = port_of_attr(handle);
	int r = iofunc_open_default(ctp, msg, handle, extra);
	if (r == EOK && p && p->opens++ == 0)
		send_ctrl((uint32_t)p->id, EV_PORT_OPEN, 1);
	return r;
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
	port_t *p = port_of_attr(((iofunc_ocb_t *)ocb)->attr);
	if (p) {
		/* Readers blocked on this descriptor will never be answered otherwise. */
		for (int i = 0; i < p->n_waiting; i++)
			if (p->waiting[i].rcvid == ctp->rcvid)
				p->waiting[i] = p->waiting[--p->n_waiting];
		iofunc_notify_remove(ctp, p->notify);
		if (p->opens > 0 && --p->opens == 0)
			send_ctrl((uint32_t)p->id, EV_PORT_OPEN, 0);
	}
	return iofunc_close_ocb_default(ctp, reserved, ocb);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
	iofunc_ocb_t *o = (iofunc_ocb_t *)ocb;
	int status = iofunc_read_verify(ctp, msg, ocb, NULL);
	if (status != EOK)
		return status;
	if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
		return ENOSYS;
	port_t *p = port_of_attr(o->attr);
	if (!p)
		return ENODEV;
	size_t want = msg->i.nbytes;
	if (want == 0) {
		_IO_SET_READ_NBYTES(ctp, 0);
		return EOK;
	}
	if (p->count > 0) {
		static uint8_t tmp[READ_MAX];
		size_t n = ring_take(p, tmp, want < sizeof tmp ? want : sizeof tmp);
		MsgReply(ctp->rcvid, (long)n, tmp, n);
		service_queues(); /* room again: take what the device was holding */
		return _RESMGR_NOREPLY;
	}
	if (o->ioflag & O_NONBLOCK)
		return EAGAIN;
	if (p->n_waiting == MAX_WAIT)
		return EBUSY;
	p->waiting[p->n_waiting++] = (waiter_t){ctp->rcvid, want};
	return _RESMGR_NOREPLY; /* answered by wake_readers() */
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
	iofunc_ocb_t *o = (iofunc_ocb_t *)ocb;
	int status = iofunc_write_verify(ctp, msg, ocb, NULL);
	if (status != EOK)
		return status;
	if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
		return ENOSYS;
	port_t *p = port_of_attr(o->attr);
	if (!p || !p->present)
		return ENODEV;
	size_t total = msg->i.nbytes, done = 0;
	uint8_t chunk[VQ_BUF_SIZE];
	while (done < total) {
		size_t n = total - done < sizeof chunk ? total - done : sizeof chunk;
		if (resmgr_msgread(ctp, chunk, n, sizeof msg->i + done) != (ssize_t)n)
			return errno;
		/* All transmit buffers busy: give the device a moment to finish some. */
		int tries = 0;
		uint32_t len;
		while (vq_send(&p->tx, chunk, n) < 0) {
			while (vq_next_used(&p->tx, &len, true) >= 0)
				;
			if (++tries > 2000)
				return done ? (_IO_SET_WRITE_NBYTES(ctp, done), EOK) : EAGAIN;
			if (tries > 1)
				usleep(500);
		}
		vq_kick(&p->tx);
		done += n;
		p->tx_bytes += n;
	}
	_IO_SET_WRITE_NBYTES(ctp, total);
	return EOK;
}

static int io_notify(resmgr_context_t *ctp, io_notify_t *msg, RESMGR_OCB_T *ocb)
{
	port_t *p = port_of_attr(((iofunc_ocb_t *)ocb)->attr);
	if (!p)
		return ENODEV;
	int trig = _NOTIFY_COND_OUTPUT; /* writes never block for long */
	if (p->count > 0)
		trig |= _NOTIFY_COND_INPUT;
	return iofunc_notify(ctp, msg, p->notify, trig, NULL, NULL);
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
	port_t *p = port_of_attr(((iofunc_ocb_t *)ocb)->attr);
	if (p)
		for (int i = 0; i < p->n_waiting; i++)
			if (p->waiting[i].rcvid == ctp->rcvid) {
				p->waiting[i] = p->waiting[--p->n_waiting];
				MsgError(ctp->rcvid, EINTR); /* a signal interrupted the read */
				logv("blocked read on port %d interrupted by a signal", p->id);
				return _RESMGR_NOREPLY;
			}
	return iofunc_unblock_default(ctp, msg, ocb);
}

/* /dev/virtio-ports/.status: a summary for humans and scripts. */
static iofunc_attr_t status_attr;

static int io_read_status(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
	int status = iofunc_read_verify(ctp, msg, ocb, NULL);
	if (status != EOK)
		return status;
	char text[2048];
	int len = snprintf(text, sizeof text, "device: 1af4:%04x at B%u:D%u:F%u, irq %d (%s), %d queues, %u interrupts\n",
			   device_id, PCI_BUS(dev.bdf), PCI_DEV(dev.bdf), PCI_FUNC(dev.bdf), dev.irq,
			   dev.msix ? "MSI-X" : "INTx", n_queues, interrupts);
	for (int i = 0; i < MAX_PORTS; i++)
		if (ports[i].present)
			len += snprintf(text + len, sizeof text - (size_t)len,
					"port %d: %-28s host %-6s guest opens %u  rx %llu B  tx %llu B  buffered %zu B\n",
					i, ports[i].name[0] ? ports[i].name : "(unnamed)", ports[i].host_open ? "open" : "closed",
					ports[i].opens, (unsigned long long)ports[i].rx_bytes,
					(unsigned long long)ports[i].tx_bytes, ports[i].count);
	iofunc_ocb_t *o = (iofunc_ocb_t *)ocb;
	size_t off = (size_t)o->offset, n = off < (size_t)len ? (size_t)len - off : 0;
	if (n > msg->i.nbytes)
		n = msg->i.nbytes;
	o->offset += n;
	MsgReply(ctp->rcvid, (long)n, text + off, n);
	return _RESMGR_NOREPLY;
}

int main(int argc, char **argv)
{
	unsigned index = 0;
	for (int c; (c = getopt(argc, argv, "vxd:")) != -1;) {
		if (c == 'v') verbose = 1;
		else if (c == 'x') dev.try_msix = true; /* MSI-X: delivered no interrupts on our QEMU image */
		else if (c == 'd') index = (unsigned)atoi(optarg);
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	/* The modern virtio-console has device id 0x1043; a transitional one 0x1003. */
	if (vdev_open(&dev, 0x1043, index) == -1 && vdev_open(&dev, 0x1003, index) == -1) {
		fprintf(stderr, "devc-virtio-console: no virtio-console device: %s\n", strerror(errno));
		return 1;
	}
	if (vdev_negotiate(&dev, 1ull << F_MULTIPORT) == -1 || !(dev.features & (1ull << F_MULTIPORT))) {
		fprintf(stderr, "devc-virtio-console: device refused VERSION_1 + MULTIPORT\n");
		return 1;
	}
	n_queues = vdev_num_queues(&dev);
	pci_device_read_did(dev.bdf, &device_id);
	/* Queues must exist before DRIVER_OK: port 0, control, then ports 1..MAX_PORTS-1. */
	if (vq_setup(&dev, &ports[0].rx, 0) || vq_setup(&dev, &ports[0].tx, 1) ||
	    vq_setup(&dev, &ctrl_rx, 2) || vq_setup(&dev, &ctrl_tx, 3)) {
		fprintf(stderr, "devc-virtio-console: queue setup failed: %s\n", strerror(errno));
		return 1;
	}
	for (int i = 1; i < MAX_PORTS && 2 * i + 3 < n_queues; i++)
		if (vq_setup(&dev, &ports[i].rx, (uint16_t)(2 * i + 2)) || vq_setup(&dev, &ports[i].tx, (uint16_t)(2 * i + 3)))
			break;
	for (uint16_t i = 0; i < VQ_SIZE; i++)
		vq_post_rx(&ctrl_rx, i);

	dpp = dispatch_create();
	iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
	connect_funcs.open = io_open;
	io_funcs.read = io_read;
	io_funcs.write = io_write;
	io_funcs.notify = io_notify;
	io_funcs.unblock = io_unblock;
	io_funcs.close_ocb = io_close_ocb;

	static resmgr_connect_funcs_t sc;
	static resmgr_io_funcs_t si;
	iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &sc, _RESMGR_IO_NFUNCS, &si);
	si.read = io_read_status;
	iofunc_attr_init(&status_attr, S_IFREG | 0444, NULL, NULL);
	resmgr_attach(dpp, &rattr, "/dev/virtio-ports/.status", _FTYPE_ANY, 0, &sc, &si, &status_attr);

	/* The device interrupt, delivered as a pulse into the same dispatch loop. */
	int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
	struct sigevent ev;
	if (dev.irq >= 0) {
		int code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_irq, NULL);
		SIGEV_PULSE_INIT(&ev, coid, 21, code, 0);
		SIGEV_MAKE_UPDATEABLE(&ev);
		MsgRegisterEvent(&ev, coid);
		if ((irq_id = InterruptAttachEvent(dev.irq, &ev, _NTO_INTR_FLAGS_TRK_MSK)) == -1) {
			perror("InterruptAttachEvent");
			dev.irq = -1;
		}
	}
	/* Slow timer: a safety net, and the only path if there is no interrupt. */
	int tcode = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_timer, NULL);
	struct sigevent tev;
	SIGEV_PULSE_INIT(&tev, coid, 10, tcode, 0);
	SIGEV_MAKE_UPDATEABLE(&tev);
	MsgRegisterEvent(&tev, coid);
	timer_t t;
	timer_create(CLOCK_MONOTONIC, &tev, &t);
	long period_ns = dev.irq >= 0 ? 100000000L : 2000000L;
	struct itimerspec its = {{0, period_ns}, {0, period_ns}};
	timer_settime(t, 0, &its, NULL);

	vdev_driver_ok(&dev);
	vq_kick(&ctrl_rx);
	send_ctrl(0, EV_DEVICE_READY, 1);
	printf("devc-virtio-console: device B%u:D%u:F%u, irq %d, %d queues, multiport%s%s%s\n", PCI_BUS(dev.bdf),
	       PCI_DEV(dev.bdf), PCI_FUNC(dev.bdf), dev.irq, n_queues,
	       dev.msix ? ", MSI-X" : ", INTx (MSI-X ", dev.msix ? "" : dev.msix_why, dev.msix ? "" : ")");
	if (dev.msix)
		printf("devc-virtio-console: %d MSI-X vectors allocated, queues use vector 0 (irq %d), %d refused\n",
		       dev.msix_vectors, dev.irq, dev.vector_refused);

	dispatch_context_t *ctp = dispatch_context_alloc(dpp);
	for (;;) {
		if ((ctp = dispatch_block(ctp)) == NULL)
			return 1;
		dispatch_handler(ctp);
	}
}
