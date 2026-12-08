/*
 * Day-1 spike: find the virtio-console PCI device, attach to it, locate its virtio structures
 * through the vendor capabilities, map them and read the device's features and configuration.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <pci/pci.h>
#include <sys/neutrino.h>

#define VIRTIO_VID 0x1af4

static const char *cfg_name[] = {"?", "common", "notify", "isr", "device", "pci"};

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	/* The x86 PCI module reads configuration space with in/out instructions (0xCF8/0xCFC):
	 * the thread needs I/O privilege first. */
	if (ThreadCtl(_NTO_TCTL_IO, 0) == -1) {
		perror("ThreadCtl(_NTO_TCTL_IO)");
		return 1;
	}
	pci_bdf_t bdf = PCI_BDF_NONE;
	pci_did_t ids[] = {0x1043, 0x1003}; /* modern, transitional */
	for (unsigned i = 0; i < 2 && bdf == PCI_BDF_NONE; i++) {
		printf("find 1af4:%04x\n", ids[i]);
		bdf = pci_device_find(0, VIRTIO_VID, ids[i], PCI_CCODE_ANY);
		printf(" -> bdf 0x%x\n", (unsigned)bdf);
	}
	if (bdf == PCI_BDF_NONE) {
		fprintf(stderr, "no virtio-console device\n");
		return 1;
	}
	pci_did_t did = 0;
	printf("read_did\n");
	pci_err_t e0 = pci_device_read_did(bdf, &did);
	printf(" -> %d did %x\n", (int)e0, did);
	printf("found 1af4:%04x at B%u:D%u:F%u\n", did, PCI_BUS(bdf), PCI_DEV(bdf), PCI_FUNC(bdf));

	pci_err_t err;
	printf("attach\n");
	pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_e_OWNER, &err);
	if (!hdl) {
		fprintf(stderr, "attach: %s\n", pci_strerror(err));
		return 1;
	}
	printf(" -> hdl %p\n", (void *)hdl);
	pci_ba_t ba[7];
	int_t nba = 7;
	err = pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
	printf("read_ba: %s, %d BARs\n", pci_strerror(err), nba);
	for (int i = 0; i < nba; i++)
		printf("  BAR%d %s addr 0x%llx size 0x%llx\n", ba[i].bar_num,
		       ba[i].type == pci_asType_e_MEM ? "mem" : "io", (unsigned long long)ba[i].addr,
		       (unsigned long long)ba[i].size);

	/* Walk the capability list; virtio's are vendor-specific (id 0x09). */
	uint8_t ptr;
	pci_device_cfg_rd8(bdf, 0x34, &ptr);
	volatile uint8_t *common = NULL, *device = NULL;
	while (ptr) {
		uint8_t id, next, type, bar;
		uint32_t off, len;
		pci_device_cfg_rd8(bdf, ptr, &id);
		pci_device_cfg_rd8(bdf, ptr + 1, &next);
		if (id == 0x09) {
			pci_device_cfg_rd8(bdf, ptr + 3, &type);
			pci_device_cfg_rd8(bdf, ptr + 4, &bar);
			pci_device_cfg_rd32(bdf, ptr + 8, &off);
			pci_device_cfg_rd32(bdf, ptr + 12, &len);
			printf("  virtio cap %-6s BAR%u offset 0x%x length 0x%x\n", type <= 5 ? cfg_name[type] : "?", bar, off, len);
			for (int i = 0; i < nba; i++)
				if (ba[i].bar_num == bar && ba[i].type == pci_asType_e_MEM && (type == 1 || type == 4)) {
					void *p = mmap_device_memory(NULL, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, ba[i].addr + off);
					if (p == MAP_FAILED)
						perror("mmap_device_memory");
					else if (type == 1)
						common = p;
					else
						device = p;
				}
		}
		ptr = next;
	}
	if (!common) {
		fprintf(stderr, "no common configuration structure mapped\n");
		return 1;
	}
	volatile uint32_t *c32 = (volatile uint32_t *)common;
	c32[0] = 0; /* device_feature_select */
	uint32_t f0 = c32[1];
	c32[0] = 1;
	uint32_t f1 = c32[1];
	uint16_t nq = *(volatile uint16_t *)(common + 18);
	uint8_t status = common[20];
	printf("device features 0x%08x%08x (VERSION_1 %s, MULTIPORT %s), %u queues, status 0x%02x\n",
	       f1, f0, (f1 & 1) ? "yes" : "no", (f0 & 2) ? "yes" : "no", nq, status);
	if (device)
		printf("console config: cols %u rows %u max_nr_ports %u\n", *(volatile uint16_t *)device,
		       *(volatile uint16_t *)(device + 2), *(volatile uint32_t *)(device + 4));
	pci_device_detach(hdl);
	return 0;
}
