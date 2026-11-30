/**
 * msc.h -- USB mass storage (Bulk-Only Transport, SCSI transparent command
 * set): USB sticks, card readers, SSD enclosures. Each MBR partition becomes
 * a vdisk (usb0p1, ...), so the FAT driver and the LLM weight store find them.
 *
 * Built into a host driver that implements usb.h's usb_bulk_configure and
 * usb_bulk_xfer (dwc3.dll, the Raspberry Pi 5).
 *
 * BSD 2-Clause License, Copyright (c) 2022-2026, Manas Kamal Choudhury
 */
#ifndef __USB_MSC_H__
#define __USB_MSC_H__

#include <stdint.h>
#include "../dwc2-otg/usb.h"

#define USB_CLASS_MASS_STORAGE 0x08
#define MSC_SUBCLASS_SCSI	   0x06
#define MSC_PROTOCOL_BULK_ONLY 0x50

/* a configured device's descriptors: claim a Bulk-Only interface if there
 * is one. Returns 1 when it became a disk */
int usb_msc_probe(usb_device_t* dev, const uint8_t* cfg, uint16_t total);
/* the device was unplugged: its disks go offline */
void usb_msc_detach(usb_device_t* dev);

#endif
