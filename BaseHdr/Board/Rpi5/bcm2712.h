/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

#ifndef __BCM2712_H__
#define __BCM2712_H__

/*
 * BCM2712 (Raspberry Pi 5) physical address map, as seen by the
 * Cortex-A76 cores. Shared by LittleBoot and KernelAA64: this header
 * holds macros only (no types, no includes), so it can be pulled into
 * LittleBoot next to its own typedefs.
 *
 *   0x00_0000_0000 ..          SDRAM, ranges listed by the DTB /memory node
 *                              (the firmware fills it; the VideoCore keeps
 *                              a hole just below 1 GiB, ATF the first 512 KiB)
 *   0x10_0000_0000 ..          PCIe root complexes, ISP, ...
 *   0x10_7C00_0000 ..          main peripheral window ("soc", 64 MiB)
 *   0x10_7FFF_9000 ..          GIC-400 (GICv2)
 *   0x1F_0000_0000 ..          RP1 south bridge, behind PCIe (not used yet)
 *
 * Addresses come from arch/arm64/boot/dts/broadcom/bcm2712.dtsi
 * (raspberrypi/linux), soc ranges <0x7c000000 0x10 0x7c000000 0x04000000>.
 */

#ifdef __TARGET_BUILD_RPI5__

/* main peripheral window */
#define BCM2712_PERIPH_BASE		0x107C000000ULL
#define BCM2712_PERIPH_SIZE		0x04000000ULL

/* 1 GiB slots LittleBoot maps as Device memory: PCIe controllers and the
 * peripheral window, GIC included */
#define BCM2712_DEVICE_GB_FIRST	0x1000000000ULL
#define BCM2712_DEVICE_GB_COUNT	2

/* BCM2835 style system timer, 1 MHz free running counter */
#define BCM2712_SYSTIMER_BASE	0x107C003000ULL

/* VideoCore property mailbox (mailbox 0 read at +0x00, mailbox 1 write
 * at +0x20), same register layout as the BCM2835 one */
#define BCM2712_MBOX_BASE		0x107C013880ULL

/* the VideoCore sees ARM SDRAM below 1 GiB through this bus alias
 * (dma-ranges <0xc0000000 0x00 0x00000000 0x40000000>); mailbox messages
 * carry bus addresses */
#define BCM2712_VC_BUS_ALIAS	0xC0000000U
#define BCM2712_VC_BUS_MASK		0x3FFFFFFFU

/* debug UART: PL011 behind the 3-pin JST connector between the two
 * micro-HDMI ports ("uart10" in the Raspberry Pi device tree) */
#define BCM2712_UART10_BASE		0x107D001000ULL
#define BCM2712_UART10_IRQ		(32 + 121)
/* clk_uart: fixed 9.216 MHz, 115200 baud is an exact divisor of 5 */
#define BCM2712_UART_CLOCK		9216000

/* power manager / watchdog, BCM2835 PM register layout */
#define BCM2712_PM_BASE			0x107D200000ULL

/* GIC-400 (GICv2): distributor, CPU interface, hypervisor and virtual
 * CPU interfaces */
#define BCM2712_GICD_BASE		0x107FFF9000ULL
#define BCM2712_GICC_BASE		0x107FFFA000ULL
#define BCM2712_GICH_BASE		0x107FFFC000ULL
#define BCM2712_GICV_BASE		0x107FFFE000ULL

/* largest SDRAM a Pi 5 ships with (16 GiB): LittleBoot sizes its static
 * page tables and the kernel's direct map for it */
#define BCM2712_MAX_RAM			0x400000000ULL

/* PCIe root complex 2 (Broadcom STB "brcm,bcm2712-pcie"), the x4 link to
 * the RP1 south bridge. Register block 0x9310 bytes; config space of the
 * devices behind it is reached through an index register and a 4 KiB
 * data window, not ECAM */
#define BCM2712_PCIE2_BASE		0x1000120000ULL
#define BCM2712_PCIE2_SIZE		0x9310
/* legacy INTA of the link (interrupt-map entry 1) */
#define BCM2712_PCIE2_INTA_SPI	229

/* outbound window: CPU 0x1f_00000000 -> PCIe 0x0 (~4 GiB, 32-bit,
 * non-prefetchable); RP1's peripherals sit at its bottom */
#define BCM2712_PCIE2_OUT_CPU	0x1F00000000ULL
#define BCM2712_PCIE2_OUT_PCI	0x0ULL
#define BCM2712_PCIE2_OUT_SIZE	0xFFFFFFFCULL

/* inbound window: PCIe 0x10_00000000 -> CPU 0x0, all 64 GiB of RAM space */
#define BCM2712_PCIE2_DMA_PCI	0x1000000000ULL
#define BCM2712_PCIE2_DMA_CPU	0x0ULL
#define BCM2712_PCIE2_DMA_SIZE	0x1000000000ULL

/* reset controllers the root complex needs: "brcm,brcmstb-reset" (the
 * bridge is line 44) and the PCIe/SATA resistor calibration block */
#define BCM2712_RESET_BASE		0x1001504318ULL
#define BCM2712_RESET_PCIE2_BRIDGE 44
#define BCM2712_PCIE_RESCAL_BASE 0x1000119500ULL

/* RP1 south bridge, the only device on the link (bus 1, slot 0) */
#define RP1_PCI_VENDOR			0x1DE4
#define RP1_PCI_DEVICE			0x0001
/* RP1 BAR0 (peripherals) and BAR2 (SRAM), as PCIe bus addresses */
#define RP1_PCI_PERIPH_BAR		0x0ULL
#define RP1_PCI_SRAM_BAR		0x400000ULL
/* RP1 peripherals as the CPU sees them through the outbound window */
#define RP1_PERIPH_BASE			(BCM2712_PCIE2_OUT_CPU + RP1_PCI_PERIPH_BAR)
#define RP1_PERIPH_SIZE			0x410000ULL
/* the two USB host controllers (Synopsys DWC3, xHCI in host mode) */
#define RP1_USBHOST0_OFFSET		0x200000ULL
#define RP1_USBHOST1_OFFSET		0x300000ULL
#define RP1_USBHOST_SIZE		0x100000ULL

/* SD card slot: SDHCI host "sdio1" (brcm,bcm2712-sdhci) and its Broadcom
 * config block; base clock clk_emmc2, a fixed 200 MHz */
#define BCM2712_SDIO1_BASE		0x1000FFF000ULL
#define BCM2712_SDIO1_CFG_BASE	0x1000FFF400ULL
#define BCM2712_SDIO1_CLOCK_HZ	200000000u

/* always-on GPIO block ("brcm,brcmstb-gpio" gio_aon), bank 0. Pin 3
 * selects the SD card I/O voltage (high 1.8 V, low 3.3 V), pin 4 switches
 * the card's power (sd_vcc, active high) */
#define BCM2712_GIO_AON_BASE	0x107D517C00ULL
#define BCM2712_GIO_SD_IO_1V8	3
#define BCM2712_GIO_SD_VCC		4

/* WLAN slot: SDHCI host "sdio2" (brcm,bcm2712-sdhci, bcm2712-ds.dtsi),
 * wired to the Infineon CYW43455 on GPIO30-35 (function sd2, 3.3 V
 * signalling, 4-bit). Same 200 MHz base clock as sdio1 */
#define BCM2712_SDIO2_BASE		0x1001100000ULL
#define BCM2712_SDIO2_CFG_BASE	0x1001100400ULL
#define BCM2712_SDIO2_IRQ		(32 + 274)

/* main GPIO block ("brcm,brcmstb-gpio" gio), bank 0 = GPIO0-31.
 * WL_ON (GPIO28, active high) powers the WLAN half of the CYW43455; the
 * device tree gives it a 150 ms start-up delay */
#define BCM2712_GIO_BASE		0x107D508500ULL
#define BCM2712_GIO_WL_ON		28
#define BCM2712_GIO_BT_ON		29
#define BCM2712_WL_ON_DELAY_MS	150

/* brcmstb GPIO bank registers (gpio-brcmstb.c), bank n at n * 0x20 */
#define BCM2712_GIO_ODEN		0x00
#define BCM2712_GIO_DATA		0x04
#define BCM2712_GIO_IODIR		0x08 /* 1 = input */

/* main pin controller (pinctrl-bcm2712.c). Its mux and pad register
 * layout differs between the C0/C1 and D0 steppings; the device tree
 * says which ("brcm,bcm2712d0-pinctrl" on D0) */
/* Bluetooth UART: uarta, brcm,bcm7271-uart (16550, 32-bit regs, reg-shift 2),
 * 96 MHz clock (clock-frequency in bcm2712-rpi-5-b.dts) */
#define BCM2712_BT_UART_BASE	0x107D50C000ULL
#define BCM2712_BT_UART_CLOCK	96000000
#define BCM2712_PINCTRL_BASE	0x107D504100ULL
#define BCM2712_PINCTRL_NODE	"pinctrl@7d504100"

#endif

#endif
