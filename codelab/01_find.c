/*
 * Step 1: find the virtio-console device on the PCI bus, take ownership of it, and list the
 * virtio structures its capabilities point to. Nothing is written to the device yet.
 */
#include <stdio.h>
#include <sys/neutrino.h>
#include <pci/pci.h>

static const char *kind[] = {"?", "common configuration", "notifications", "interrupt status",
			     "device configuration", "PCI configuration access"};

int main(void)
{
	/* libpci reads PCI configuration space with in/out instructions on x86: ask for I/O
	 * privilege first, or the first config read kills the process. */
	if (ThreadCtl(_NTO_TCTL_IO, 0) == -1) {
		perror("ThreadCtl(_NTO_TCTL_IO)");
		return 1;
	}
	pci_bdf_t bdf = pci_device_find(0, 0x1af4, 0x1043, PCI_CCODE_ANY);
	if (bdf == PCI_BDF_NONE) {
		fprintf(stderr, "no virtio-console device (vendor 1af4, device 1043)\n");
		return 1;
	}
	printf("virtio-console at bus %u, device %u, function %u\n", PCI_BUS(bdf), PCI_DEV(bdf), PCI_FUNC(bdf));

	/* OWNER: no other driver may attach to it while we hold it. */
	pci_err_t err;
	pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_e_OWNER, &err);
	if (!hdl) {
		fprintf(stderr, "pci_device_attach: %s\n", pci_strerror(err));
		return 1;
	}

	/* The base address registers: where the device's memory regions appear. */
	pci_ba_t ba[7];
	int_t nba = 7;
	pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
	for (int i = 0; i < nba; i++)
		printf("  BAR%d: %s at 0x%llx\n", ba[i].bar_num,
		       ba[i].type == pci_asType_e_MEM ? "memory" : "I/O ports", (unsigned long long)ba[i].addr);

	/* The capability list starts at offset 0x34 of configuration space. Each entry: id, next.
	 * virtio's are vendor-specific (id 0x09): type, BAR, offset and length in that BAR. */
	uint8_t ptr;
	pci_device_cfg_rd8(bdf, 0x34, &ptr);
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
			printf("  virtio %-24s BAR%u + 0x%04x, %u bytes\n", type <= 5 ? kind[type] : "?", bar, off, len);
		} else {
			printf("  capability 0x%02x%s\n", id, id == 0x11 ? " (MSI-X)" : "");
		}
		ptr = next;
	}
	pci_device_detach(hdl);
	return 0;
}
