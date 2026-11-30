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

#include <Board/Rpi5/rpi5_pcie.h>
#include <Mm/vmmngr.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <aucon.h>
#include <Drivers/uart.h>
#include <bordoisila_io.h>

#ifdef __TARGET_BUILD_RPI5__

/*
 * BCM2712 PCIe root complex 2 -> RP1.
 *
 * Bring-up order and register values follow the Broadcom STB PCIe
 * programming sequence (Linux drivers/pci/controller/pcie-brcmstb.c for
 * the BCM2712, the same sequence Circle's CBcmPCIeHostBridge runs):
 *
 *   resistor calibration, bridge reset pulse, SerDes power up, 54 MHz
 *   reference clock PLL setup, bus/burst/inbound/outbound windows,
 *   PERST# release, wait for the link, then the root port's bridge
 *   header and RP1's BARs.
 *
 * The root complex is left as the firmware left it if the link is
 * already up: the Pi 5 firmware may have trained it for its own use of
 * RP1, and a second reset only costs time.
 *
 * Interrupts are not used yet (MSI through the MIP, INTA on SPI 229):
 * the first users of RP1, the DWC3 USB hosts, are polled.
 */

/* root port config header (bus 0 is this register block) */
#define PCI_CFG_COMMAND			0x04
#define PCI_CFG_CLASS_REV		0x08
#define PCI_CFG_CACHE_LINE		0x0C
#define PCI_CFG_HEADER_TYPE		0x0E
#define PCI_CFG_BAR0			0x10
#define PCI_CFG_BAR1			0x14
#define PCI_CFG_BAR2			0x18
#define PCI_CFG_BAR3			0x1C
#define PCI_CFG_PRIMARY_BUS		0x18 /* type 1 header */
#define PCI_CFG_SECONDARY_BUS	0x19
#define PCI_CFG_SUBORDINATE_BUS 0x1A
#define PCI_CFG_MEMORY_BASE		0x20
#define PCI_CFG_MEMORY_LIMIT	0x22
#define PCI_CFG_INTERRUPT_PIN	0x3D
#define PCI_CFG_BRIDGE_CONTROL	0x3E

#define PCI_COMMAND_MEMORY		(1u << 1)
#define PCI_COMMAND_MASTER		(1u << 2)
#define PCI_COMMAND_PARITY		(1u << 6)
#define PCI_COMMAND_SERR		(1u << 8)
#define PCI_BRIDGE_CTL_PARITY	(1u << 0)
#define PCI_BAR_MEM_TYPE_64		(2u << 1)

/* PCI Express capability of the root port */
#define RC_PCIE_CAP				0x00AC
#define RC_PCIE_LNKCAP			(RC_PCIE_CAP + 0x0C)
#define RC_PCIE_LNKSTA			(RC_PCIE_CAP + 0x12)
#define RC_PCIE_RTCTL			(RC_PCIE_CAP + 0x1C)
#define RC_PCIE_LNKCTL2			(RC_PCIE_CAP + 0x30)
#define RC_PCIE_RTCTL_CRSSVE	(1u << 4)
#define RC_PCIE_GEN				2 /* max-link-speed in the device tree */

/* root complex registers */
#define RC_VENDOR_SPECIFIC_REG1 0x0188 /* [3:2] BAR2 endian mode */
#define RC_PRIV1_ID_VAL3		0x043C /* [23:0] class code */
#define RC_PRIV1_LINK_CAP		0x04DC /* [11:10] ASPM support */
#define RC_TL_VDM_CTL1			0x0A0C
#define RC_TL_VDM_CTL0			0x0A20
#define RC_DL_MDIO_ADDR			0x1100
#define RC_DL_MDIO_WR_DATA		0x1104
#define RC_DL_MDIO_RD_DATA		0x1108
#define RC_PL_PHY_CTL_15		0x184C /* [7:0] PM clock period */

#define MISC_CTRL				0x4008
#define MISC_OUT_WIN0_LO		0x400C
#define MISC_OUT_WIN0_HI		0x4010
#define MISC_RC_BAR1_CONFIG_LO	0x402C
#define MISC_RC_BAR2_CONFIG_LO	0x4034
#define MISC_RC_BAR2_CONFIG_HI	0x4038
#define MISC_RC_BAR3_CONFIG_LO	0x403C
#define MISC_RC_CONFIG_RETRY_TO 0x405C
#define MISC_PCIE_CTRL			0x4064
#define MISC_PCIE_STATUS		0x4068
#define MISC_REVISION			0x406C
#define MISC_OUT_WIN0_BASE_LIMIT 0x4070
#define MISC_OUT_WIN0_BASE_HI	0x4080
#define MISC_OUT_WIN0_LIMIT_HI	0x4084
#define MISC_CTRL_1				0x40A0
#define MISC_UBUS_CTRL			0x40A4
#define MISC_UBUS_TIMEOUT		0x40A8
#define MISC_UBUS_BAR2_REMAP	0x40B4
#define MISC_VDM_QOS_MAP_HI		0x4164
#define MISC_VDM_QOS_MAP_LO		0x4168
#define MISC_AXI_INTF_CTRL		0x416C
#define MISC_AXI_READ_ERR_DATA	0x4170
#define MISC_HARD_DEBUG			0x4304

#define EXT_CFG_DATA			0x8000
#define EXT_CFG_INDEX			0x9000

/* MISC_CTRL fields */
#define MISC_CTRL_RCB_MPS_MODE	(1u << 10)
#define MISC_CTRL_SCB_ACCESS_EN (1u << 12)
#define MISC_CTRL_CFG_READ_UR	(1u << 13)
#define MISC_CTRL_BURST_SHIFT	20
#define MISC_CTRL_BURST_MASK	(3u << 20)
#define MISC_CTRL_BURST_256		1
#define MISC_CTRL_SCB0_SHIFT	27
#define MISC_CTRL_SCB0_MASK		(0x1Fu << 27)

#define PCIE_CTRL_PERSTB		(1u << 2) /* 1 = PERST# released */
#define PCIE_STATUS_PHYLINKUP	(1u << 4)
#define PCIE_STATUS_DL_ACTIVE	(1u << 5)

#define HARD_DEBUG_CLKREQ_DEBUG (1u << 1)
#define HARD_DEBUG_CLKREQ_L1SS	(1u << 21)
#define HARD_DEBUG_SERDES_IDDQ	(1u << 27)

#define UBUS_CTRL_REPLY_ERR_DIS (1u << 13)
#define UBUS_CTRL_DECERR_DIS	(1u << 19)
#define AXI_REQFIFO_QOS_PROP	(1u << 7)
#define CTRL_1_VDM_QOS_CONTROL	(1u << 5)
#define VDM_CTL0_ENABLED		(1u << 16)
#define VDM_CTL0_IGNORETAG		(1u << 17)
#define VDM_CTL0_IGNOREVNDRID	(1u << 18)

/* MDIO to the SerDes */
#define MDIO_CMD_WRITE			0
#define MDIO_DONE				(1u << 31)

/* brcmstb reset controller, bank layout */
#define SW_INIT_SET				0x00
#define SW_INIT_CLEAR			0x04
#define SW_INIT_BANK_SIZE		0x18

/* rescal block */
#define RESCAL_START			0x0
#define RESCAL_STATUS			0x8

/* RP1 is a PCIe-PCI "network" class device: 02/00/00 */
#define RP1_CLASS_CODE			0x020000

static volatile uint8_t* rc;	   /* root complex register block */
static volatile uint8_t* resetc;   /* reset controller bank 0 */
static volatile uint8_t* rescal;   /* resistor calibration block */
static bool rp1_up;
static int rp1_selected = -1;	   /* index currently in EXT_CFG_INDEX */

static inline uint32_t rcRead(uint32_t off) {
	return bordoisila_rd32(rc, off);
}

static inline void rcWrite(uint32_t off, uint32_t v) {
	bordoisila_wr32(rc, off, v);
}

static inline void rcModify(uint32_t off, uint32_t clear, uint32_t set) {
	rcWrite(off, (rcRead(off) & ~clear) | set);
}

/* busy wait on the generic counter: no scheduler yet, no wfi */
static void pcieDelayUS(uint64_t us) {
	uint64_t ticks = (get_cntfrq_el0() / 1000000ULL) * us;
	uint64_t start = get_cntpct_el0();
	while ((get_cntpct_el0() - start) < ticks)
		;
}

/**
 * @brief pcieMdioWrite -- write a SerDes register through the MDIO bridge
 * @return true when the write completed
 */
static bool pcieMdioWrite(uint8_t port, uint8_t reg, uint16_t data) {
	uint32_t pkt = ((uint32_t)port << 22) | ((uint32_t)MDIO_CMD_WRITE << 20) | reg;
	rcWrite(RC_DL_MDIO_ADDR, pkt);
	(void)rcRead(RC_DL_MDIO_ADDR);
	rcWrite(RC_DL_MDIO_WR_DATA, MDIO_DONE | data);
	for (int tries = 0; tries < 10; tries++) {
		if (!(rcRead(RC_DL_MDIO_WR_DATA) & MDIO_DONE))
			return true;
		pcieDelayUS(10);
	}
	return false;
}

/**
 * @brief pcieResetLine -- assert or release one brcmstb reset line
 */
static void pcieResetLine(uint32_t id, bool assert_) {
	volatile uint32_t* bank =
		(volatile uint32_t*)(resetc + (id >> 5) * SW_INIT_BANK_SIZE);
	bank[(assert_ ? SW_INIT_SET : SW_INIT_CLEAR) / 4] = 1u << (id & 31);
	pcieDelayUS(200);
}

/**
 * @brief pcieRescal -- run the PCIe/SATA resistor calibration
 * @return true when the calibration finished
 */
static bool pcieRescal() {
	volatile uint32_t* r = (volatile uint32_t*)rescal;
	r[RESCAL_START / 4] |= 1;
	if (!(r[RESCAL_START / 4] & 1))
		return false;
	for (int tries = 0; tries < 40; tries++) {
		if (r[RESCAL_STATUS / 4] & 1) {
			r[RESCAL_START / 4] &= ~1u;
			return true;
		}
		pcieDelayUS(25);
	}
	return false;
}

static bool pcieLinkUp() {
	uint32_t s = rcRead(MISC_PCIE_STATUS);
	return (s & PCIE_STATUS_DL_ACTIVE) && (s & PCIE_STATUS_PHYLINKUP);
}

/* inbound "BAR" size field: 4..32 KiB -> 0x1c.., 64 KiB..32 GiB -> 1.. */
static uint32_t pcieEncodeInboundSize(uint64_t size) {
	int lg = 0;
	while ((1ULL << lg) < size)
		lg++;
	if (lg >= 12 && lg <= 15)
		return (uint32_t)(lg - 12) + 0x1C;
	if (lg >= 16 && lg <= 37)
		return (uint32_t)(lg - 15);
	return 0;
}

/**
 * @brief pcieSetOutboundWindow -- CPU [cpu, cpu + size) -> PCIe pci
 */
static void pcieSetOutboundWindow(uint64_t cpu, uint64_t pci, uint64_t size) {
	rcWrite(MISC_OUT_WIN0_LO, (uint32_t)pci);
	rcWrite(MISC_OUT_WIN0_HI, (uint32_t)(pci >> 32));
	uint64_t base_mb = cpu >> 20;
	uint64_t limit_mb = (cpu + size - 1) >> 20;
	rcModify(MISC_OUT_WIN0_BASE_LIMIT, 0xFFF0u, ((uint32_t)base_mb << 4) & 0xFFF0u);
	rcModify(MISC_OUT_WIN0_BASE_LIMIT, 0xFFF00000u, ((uint32_t)limit_mb << 20) & 0xFFF00000u);
	rcModify(MISC_OUT_WIN0_BASE_HI, 0xFFu, (uint32_t)(base_mb >> 12) & 0xFFu);
	rcModify(MISC_OUT_WIN0_LIMIT_HI, 0xFFu, (uint32_t)(limit_mb >> 12) & 0xFFu);
}

/**
 * @brief pcieSetupRootComplex -- everything before PERST# is released
 */
static void pcieSetupRootComplex() {
	/* bridge reset pulse, then power the SerDes */
	pcieResetLine(BCM2712_RESET_PCIE2_BRIDGE, true);
	pcieResetLine(BCM2712_RESET_PCIE2_BRIDGE, false);
	rcModify(MISC_HARD_DEBUG, HARD_DEBUG_SERDES_IDDQ, 0);
	(void)rcRead(MISC_HARD_DEBUG);
	pcieDelayUS(200);

	/* PLL for the 54 MHz crystal reference clock */
	static const uint8_t pll_reg[] = { 0x16, 0x17, 0x18, 0x19, 0x1B, 0x1C, 0x1E };
	static const uint16_t pll_val[] = { 0x50B9, 0xBDA1, 0x0094, 0x97B4, 0x5030, 0x5030, 0x0007 };
	pcieMdioWrite(0, 0x1F, 0x1600);
	for (unsigned i = 0; i < sizeof(pll_reg); i++)
		pcieMdioWrite(0, pll_reg[i], pll_val[i]);
	pcieDelayUS(200);

	/* L1 substates errata: PM clock period 18.52 ns */
	rcModify(RC_PL_PHY_CTL_15, 0xFFu, 0x12);

	uint32_t ctrl = rcRead(MISC_CTRL);
	ctrl |= MISC_CTRL_SCB_ACCESS_EN | MISC_CTRL_CFG_READ_UR | MISC_CTRL_RCB_MPS_MODE;
	ctrl = (ctrl & ~MISC_CTRL_BURST_MASK) | (MISC_CTRL_BURST_256 << MISC_CTRL_BURST_SHIFT);
	rcWrite(MISC_CTRL, ctrl);

	/* QoS: no forwarding search (broken on BCM2712C0), VDMs to priority */
	rcModify(MISC_AXI_INTF_CTRL, AXI_REQFIFO_QOS_PROP, 0);
	rcModify(MISC_CTRL_1, CTRL_1_VDM_QOS_CONTROL, 0);
	rcModify(MISC_CTRL_1, 0, CTRL_1_VDM_QOS_CONTROL);
	rcWrite(MISC_VDM_QOS_MAP_LO, 0xBBAA9888); /* brcm,vdm-qos-map */
	rcWrite(MISC_VDM_QOS_MAP_HI, 0xBBAA9888);
	rcWrite(RC_TL_VDM_CTL1, 0);
	rcModify(RC_TL_VDM_CTL0, 0, VDM_CTL0_ENABLED | VDM_CTL0_IGNORETAG | VDM_CTL0_IGNOREVNDRID);

	/* inbound: PCIe 0x10_00000000 -> all of RAM space (RC_BAR2) */
	uint32_t size_code = pcieEncodeInboundSize(BCM2712_PCIE2_DMA_SIZE);
	rcWrite(MISC_RC_BAR2_CONFIG_LO, (uint32_t)BCM2712_PCIE2_DMA_PCI | size_code);
	rcWrite(MISC_RC_BAR2_CONFIG_HI, (uint32_t)(BCM2712_PCIE2_DMA_PCI >> 32));
	rcModify(MISC_UBUS_BAR2_REMAP, 0, 1);
	int scb_log2 = 0;
	while ((1ULL << scb_log2) < BCM2712_PCIE2_DMA_SIZE)
		scb_log2++;
	rcModify(MISC_CTRL, MISC_CTRL_SCB0_MASK, (uint32_t)(scb_log2 - 15) << MISC_CTRL_SCB0_SHIFT);

	/* failed reads return all ones instead of an AXI error (SError) */
	rcModify(MISC_UBUS_CTRL, 0, UBUS_CTRL_REPLY_ERR_DIS | UBUS_CTRL_DECERR_DIS);
	rcWrite(MISC_AXI_READ_ERR_DATA, 0xFFFFFFFF);
	/* UBUS timeout 250 ms, config retry ~240 ms (750 MHz clocks) */
	rcWrite(MISC_UBUS_TIMEOUT, 0x0B2D0000);
	rcWrite(MISC_RC_CONFIG_RETRY_TO, 0x0ABA0000);

	/* PCIe -> GISB (RC_BAR1) and PCIe -> SCB (RC_BAR3) windows off */
	rcModify(MISC_RC_BAR1_CONFIG_LO, 0x1Fu, 0);
	rcModify(MISC_RC_BAR3_CONFIG_LO, 0x1Fu, 0);

	/* ASPM: L1 only (aspm-no-l0s), generation 2 */
	rcModify(RC_PRIV1_LINK_CAP, 0xC00u, 2u << 10);
	rcModify(RC_PCIE_LNKCAP, 0xFu, RC_PCIE_GEN);
	*(volatile uint16_t*)(rc + RC_PCIE_LNKCTL2) =
		(*(volatile uint16_t*)(rc + RC_PCIE_LNKCTL2) & ~0xFu) | RC_PCIE_GEN;

	/* the root port reports itself as a PCI-PCI bridge */
	rcModify(RC_PRIV1_ID_VAL3, 0xFFFFFFu, 0x060400);

	pcieSetOutboundWindow(BCM2712_PCIE2_OUT_CPU, BCM2712_PCIE2_OUT_PCI, BCM2712_PCIE2_OUT_SIZE);

	/* little endian inbound */
	rcModify(RC_VENDOR_SPECIFIC_REG1, 0xCu, 0);
}

/**
 * @brief pcieEnableRootPort -- bus numbers, memory window and bus
 * mastering of the root port's bridge header (bus 0 = rc block)
 */
static bool pcieEnableRootPort() {
	if ((rcRead(PCI_CFG_CLASS_REV) >> 8) != 0x060400 ||
		(rc[PCI_CFG_HEADER_TYPE] & 0x7F) != 1)
		return false;
	rc[PCI_CFG_CACHE_LINE] = 64 / 4;
	rc[PCI_CFG_PRIMARY_BUS] = 0;
	rc[PCI_CFG_SECONDARY_BUS] = 1;
	rc[PCI_CFG_SUBORDINATE_BUS] = 1;
	/* forward the whole RP1 window, 1 MiB granularity */
	uint64_t win_end = BCM2712_PCIE2_OUT_PCI + RP1_PCI_SRAM_BAR + 0xFFFFF;
	*(volatile uint16_t*)(rc + PCI_CFG_MEMORY_BASE) = (uint16_t)((BCM2712_PCIE2_OUT_PCI >> 16) & 0xFFF0);
	*(volatile uint16_t*)(rc + PCI_CFG_MEMORY_LIMIT) = (uint16_t)((win_end >> 16) & 0xFFF0);
	*(volatile uint16_t*)(rc + PCI_CFG_BRIDGE_CONTROL) = PCI_BRIDGE_CTL_PARITY;
	*(volatile uint16_t*)(rc + RC_PCIE_RTCTL) = RC_PCIE_RTCTL_CRSSVE;
	*(volatile uint16_t*)(rc + PCI_CFG_COMMAND) =
		PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_COMMAND_PARITY | PCI_COMMAND_SERR;
	return true;
}

/**
 * @brief AuRPI5PCIeSelect -- point the config data window at bus/dev/func
 */
void AuRPI5PCIeSelect(int bus, int dev, int func) {
	if (!rc || bus == 0)
		return;
	int index = (bus << 20) | ((dev & 0x1F) << 15) | ((func & 7) << 12);
	if (index == rp1_selected)
		return;
	rcWrite(EXT_CFG_INDEX, (uint32_t)index);
	(void)rcRead(EXT_CFG_INDEX);
	rp1_selected = index;
}

/**
 * @brief AuRPI5PCIeConfigAddress -- virtual address of the config space
 * of bus/dev/func, 0 if no such device can exist
 */
uint64_t AuRPI5PCIeConfigAddress(int bus, int dev, int func) {
	if (!rc)
		return 0;
	/* bus 0: the root port only; bus 1: the far end of a point to point
	 * link, slot 0 only. Probing other slots would only return all ones
	 * after a config retry timeout each. */
	if (bus == 0)
		return (dev == 0 && func == 0) ? (uint64_t)rc : 0;
	if (bus != 1 || dev != 0 || !rp1_up)
		return 0;
	AuRPI5PCIeSelect(bus, dev, func);
	return (uint64_t)(rc + EXT_CFG_DATA);
}

/**
 * @brief pcieEnableRP1 -- RP1's BARs into the outbound window, memory
 * decoding and bus mastering on
 */
static bool pcieEnableRP1() {
	AuRPI5PCIeSelect(1, 0, 0);
	volatile uint8_t* cfg = rc + EXT_CFG_DATA;
	uint32_t id = *(volatile uint32_t*)cfg;
	uint32_t class_rev = *(volatile uint32_t*)(cfg + PCI_CFG_CLASS_REV);
	AuTextOut("[rpi5-pcie]: bus 1 slot 0: %x:%x class %x \r\n", id & 0xFFFF, id >> 16,
			  class_rev >> 8);
	if ((id & 0xFFFF) != RP1_PCI_VENDOR || (id >> 16) != RP1_PCI_DEVICE ||
		(class_rev >> 8) != RP1_CLASS_CODE)
		return false;

	cfg[PCI_CFG_CACHE_LINE] = 64 / 4;
	*(volatile uint32_t*)(cfg + PCI_CFG_BAR0) = (uint32_t)RP1_PCI_PERIPH_BAR | PCI_BAR_MEM_TYPE_64;
	*(volatile uint32_t*)(cfg + PCI_CFG_BAR1) = (uint32_t)(RP1_PCI_PERIPH_BAR >> 32);
	*(volatile uint32_t*)(cfg + PCI_CFG_BAR2) = (uint32_t)RP1_PCI_SRAM_BAR | PCI_BAR_MEM_TYPE_64;
	*(volatile uint32_t*)(cfg + PCI_CFG_BAR3) = (uint32_t)(RP1_PCI_SRAM_BAR >> 32);
	if (cfg[PCI_CFG_INTERRUPT_PIN] != 1)
		cfg[PCI_CFG_INTERRUPT_PIN] = 1; /* INTA */
	*(volatile uint16_t*)(cfg + PCI_CFG_COMMAND) =
		PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_COMMAND_PARITY | PCI_COMMAND_SERR;
	return true;
}

/**
 * @brief AuRPI5PCIeInitialize -- bring the link to RP1 up and enable it
 * @return true if RP1 answered
 */
bool AuRPI5PCIeInitialize() {
	rc = (volatile uint8_t*)AuMapMMIO(BCM2712_PCIE2_BASE,
									 (BCM2712_PCIE2_SIZE + PAGE_SIZE - 1) / PAGE_SIZE);
	resetc = (volatile uint8_t*)AuMapMMIO(BCM2712_RESET_BASE & ~(PAGE_SIZE - 1), 1) +
			 (BCM2712_RESET_BASE & (PAGE_SIZE - 1));
	rescal = (volatile uint8_t*)AuMapMMIO(BCM2712_PCIE_RESCAL_BASE & ~(PAGE_SIZE - 1), 1) +
			 (BCM2712_PCIE_RESCAL_BASE & (PAGE_SIZE - 1));

	AuTextOut("[rpi5-pcie]: root complex rev %x, status %x \r\n",
			  rcRead(MISC_REVISION) & 0xFFFF, rcRead(MISC_PCIE_STATUS));

	if (!pcieLinkUp()) {
		if (!pcieRescal())
			AuTextOut("[rpi5-pcie]: rescal did not finish \r\n");
		pcieSetupRootComplex();

		/* release PERST#, then 100 ms for the device (PCIe CEM 2.2) and
		 * up to 100 ms more for the link to train */
		rcModify(MISC_PCIE_CTRL, 0, PCIE_CTRL_PERSTB);
		pcieDelayUS(100000);
		for (int waited = 0; waited < 100 && !pcieLinkUp(); waited += 5)
			pcieDelayUS(5000);
		if (!pcieLinkUp()) {
			AuTextOut("[rpi5-pcie]: link to RP1 did not come up (status %x) \r\n",
					  rcRead(MISC_PCIE_STATUS));
			return false;
		}
		/* CLKREQ# handling as the BCM2712 wants it with ASPM L1 */
		rcModify(MISC_HARD_DEBUG, HARD_DEBUG_CLKREQ_DEBUG | HARD_DEBUG_CLKREQ_L1SS, 0);
	} else {
		AuTextOut("[rpi5-pcie]: link already up from the firmware \r\n");
		pcieSetOutboundWindow(BCM2712_PCIE2_OUT_CPU, BCM2712_PCIE2_OUT_PCI,
							  BCM2712_PCIE2_OUT_SIZE);
	}

	if (!pcieEnableRootPort()) {
		AuTextOut("[rpi5-pcie]: root port header not a PCI bridge \r\n");
		return false;
	}
	rp1_up = pcieEnableRP1();
	if (!rp1_up) {
		AuTextOut("[rpi5-pcie]: RP1 not found behind the root port \r\n");
		return false;
	}
	AuRPI5PCIeReport();
	return true;
}

/**
 * @brief AuRPI5PCIeReport -- one line about the link and RP1
 */
void AuRPI5PCIeReport() {
	if (!rc) {
		AuTextOut("[rpi5-pcie]: not initialized \r\n");
		return;
	}
	uint16_t lnksta = *(volatile uint16_t*)(rc + RC_PCIE_LNKSTA);
	AuTextOut("[rpi5-pcie]: link %s gen %d x%d, RP1 %s \r\n", pcieLinkUp() ? "up" : "down",
			  lnksta & 0xF, (lnksta >> 4) & 0x3F, rp1_up ? "enabled" : "missing");
}

/**
 * @brief AuRPI5RP1Available -- RP1's peripherals answer at RP1_PERIPH_BASE
 */
bool AuRPI5RP1Available() {
	return rp1_up;
}

#endif
