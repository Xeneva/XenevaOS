/**
 * qemu_main.cpp -- xhcitest.dll: the Pi 5 USB host (this directory's
 * xHCI code with the HID, UVC and mass storage class drivers) on QEMU
 * virt, against a second, NEC xHCI controller. The kernel's own xHCI
 * driver keeps the first (qemu-xhci: keyboard, tablet).
 *
 *   make xhcitest   (links against the QEMU kernel's KernelAA64.lib)
 *   audrv.cnf:      (N)[4147,404]/xhcitest.dll |        (0x1033:0x0194)
 *   QEMU:           -device nec-usb-xhci,id=xt,addr=0x1e
 *                   -drive if=none,id=ud,format=raw,file=DISK.img
 *                   -device usb-storage,bus=xt.0,drive=ud
 *
 * QEMU's DMA is coherent and sees physical memory as is: no bus offset.
 *
 * BSD 2-Clause License, Copyright (c) 2022-2026, Manas Kamal Choudhury
 */

#include <aurora.h>
#include <aucon.h>
#include <Drivers/uart.h>
#include <Mm/vmmngr.h>
#include <pcie.h>
#include "xhci.h"
#include "../dwc2-otg/usb_hid.h"
#include "../dwc2-otg/usb_midi.h"

#define NEC_XHCI_VENDOR 0x1033
#define NEC_XHCI_DEVICE 0x0194
#define PCI_COMMAND_REG 0x04

static xhci_hc_t test_hc;

AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	int bus = 0, dev = 0, func = 0;
	uint64_t pci = AuPCIEScanVendorDevice(NEC_XHCI_VENDOR, NEC_XHCI_DEVICE, &bus, &dev, &func);
	if (!pci) {
		AuTextOut("[xhcitest]: no NEC xHCI controller \r\n");
		return 1;
	}
	/* memory space and bus master */
	uint32_t cmd = AuPCIERead(pci, PCI_COMMAND_REG, bus, dev, func);
	AuPCIEWrite(pci, PCI_COMMAND_REG, cmd | 0x6, bus, dev, func);
	size_t barsz = 0;
	uint64_t bar = AuPCIEReadBAR(pci, (uint16_t)bus, (uint16_t)dev, (uint16_t)func, 0, &barsz) & ~0xFull;
	if (!bar) {
		AuTextOut("[xhcitest]: BAR 0 not assigned \r\n");
		return 1;
	}
	if (barsz < 0x4000)
		barsz = 0x4000;
	volatile uint8_t* base = (volatile uint8_t*)AuMapMMIO(bar, (barsz + 4095) / 4096);
	xhci_dma_offset = 0;
	if (xhci_hc_init(&test_hc, base, 0) != USB_OK) {
		AuTextOut("[xhcitest]: xHCI initialization failed \r\n");
		return 1;
	}
	int found = xhci_enumerate(&test_hc);
	AuTextOut("[xhcitest]: %d port(s), %d device(s) \r\n", test_hc.max_ports, found);
	/* /dev/midi, even with no MIDI device yet: one may be plugged later */
	usb_midi_publish();
	usb_hid_start();
	return 0;
}

AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 0;
}
