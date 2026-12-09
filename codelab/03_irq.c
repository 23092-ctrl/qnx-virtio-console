/*
 * Step 3: the same driver as step 2, woken by the device's interrupt instead of a 1 ms poll.
 * The interrupt arrives as a pulse on a channel, so the thread waits in MsgReceivePulse() and
 * uses no CPU at all while nothing happens.
 */
#define STEP3
#include "02_echo.c"

#define CODE_IRQ 1
#define CODE_END 2

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	if (start() == -1)
		return 1;

	/* Which interrupt line the PCI server assigned to the device. */
	pci_irq_t irq;
	int_t nirq = 1;
	if (pci_device_read_irq(dev.hdl, &nirq, &irq) != PCI_ERR_OK || nirq < 1) {
		fprintf(stderr, "no interrupt assigned\n");
		return 1;
	}

	/* A channel, and a pulse on it for the interrupt. MsgRegisterEvent() registers the event
	 * for this connection: QNX 8 lets servers refuse events that were not registered. */
	int chid = ChannelCreate(_NTO_CHF_PRIVATE);
	int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
	struct sigevent ev;
	SIGEV_PULSE_INIT(&ev, coid, 21, CODE_IRQ, 0);
	SIGEV_MAKE_UPDATEABLE(&ev);
	MsgRegisterEvent(&ev, coid);
	/* TRK_MSK: the kernel masks the line when it fires, until we call InterruptUnmask(). */
	int id = InterruptAttachEvent(irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
	if (id == -1) {
		perror("InterruptAttachEvent");
		return 1;
	}
	printf("interrupt %d attached\n", (int)irq);

	/* A second pulse, from a timer, to end the run. */
	struct sigevent tev;
	SIGEV_PULSE_INIT(&tev, coid, 10, CODE_END, 0);
	SIGEV_MAKE_UPDATEABLE(&tev);
	MsgRegisterEvent(&tev, coid);
	timer_t timer;
	timer_create(CLOCK_MONOTONIC, &tev, &timer);
	struct itimerspec its = {.it_value = {seconds, 0}}; /* once, after `seconds` */
	timer_settime(timer, 0, &its, NULL);

	unsigned long interrupts = 0, echoed = 0;
	for (;;) {
		struct _pulse p;
		if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1 || p.code == CODE_END)
			break;
		(void)*dev.isr;                 /* reading the ISR register acknowledges the device */
		echoed += service();
		interrupts++;
		InterruptUnmask(irq, id);       /* ready for the next one */
	}
	printf("%lu buffers echoed, %lu interrupts in %d s\n", echoed, interrupts, seconds);
	return 0;
}
