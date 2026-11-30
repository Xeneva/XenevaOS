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

#include "cyw43455.h"
#include <aucon.h>

/*
 * Chip recognition and the core list (brcmfmac chip.c:
 * brcmf_chip_recognition, brcmf_chip_dmp_erom_scan,
 * brcmf_chip_dmp_get_regaddr, brcmf_chip_cores_check)
 * Transparency: Linux source tree as reference for developing this piece
 * of code.
 */

const char* cyw_core_name(uint16_t id) {
	switch (id) {
	case BCMA_CORE_CHIPCOMMON:
		return "chipcommon";
	case BCMA_CORE_INTERNAL_MEM:
		return "socram";
	case BCMA_CORE_80211:
		return "80211";
	case BCMA_CORE_PMU:
		return "pmu";
	case BCMA_CORE_SDIO_DEV:
		return "sdio-dev";
	case BCMA_CORE_ARM_CM3:
		return "arm-cm3";
	case BCMA_CORE_ARM_CR4:
		return "arm-cr4";
	case BCMA_CORE_GCI:
		return "gci";
	case BCMA_CORE_SYS_MEM:
		return "sysmem";
	case 0x83C:
		return "pcie2";
	default:
		return "?";
	}
}

const CywCore* cyw_chip_get_core(Cyw43455* dev, uint16_t id) {
	for (uint32_t i = 0; i < dev->ncores; i++)
		if (dev->cores[i].id == id)
			return &dev->cores[i];
	return 0;
}

static int erom_desc(Cyw43455* dev, uint32_t* eromaddr, uint8_t* type, uint32_t* val) {
	int r = cyw_bp_read32(dev, *eromaddr, val);
	if (r)
		return r;
	*eromaddr += 4;
	if (type) {
		*type = (uint8_t)(*val & DMP_DESC_TYPE_MSK);
		if ((*type & ~DMP_DESC_ADDRSIZE_GT32) == DMP_DESC_ADDRESS)
			*type = DMP_DESC_ADDRESS;
	}
	return 0;
}

/* @brief erom_regaddr -- register and wrapper base of the component the scan stands in;
 * 1 = no usable address, negative = bus error */
static int erom_regaddr(Cyw43455* dev, uint32_t* eromaddr, uint32_t* regbase, uint32_t* wrapbase) {
	uint8_t desc = 0, wraptype;
	uint32_t val = 0;
	*regbase = 0;
	*wrapbase = 0;
	int r = erom_desc(dev, eromaddr, &desc, &val);
	if (r)
		return r;
	if (desc == DMP_DESC_MASTER_PORT) {
		wraptype = DMP_SLAVE_TYPE_MWRAP;
	} else if (desc == DMP_DESC_ADDRESS) {
		*eromaddr -= 4;
		wraptype = DMP_SLAVE_TYPE_SWRAP;
	} else {
		*eromaddr -= 4;
		return 1;
	}

	do {
		do {
			r = erom_desc(dev, eromaddr, &desc, &val);
			if (r)
				return r;
			if (desc == DMP_DESC_EOT) {
				*eromaddr -= 4;
				return 1;
			}
		} while (desc != DMP_DESC_ADDRESS && desc != DMP_DESC_COMPONENT);

		/* crossed into the next component */
		if (desc == DMP_DESC_COMPONENT) {
			*eromaddr -= 4;
			return 0;
		}

		uint32_t skip = 0;
		if (val & DMP_DESC_ADDRSIZE_GT32)
			erom_desc(dev, eromaddr, 0, &skip);
		uint32_t sztype = (val & DMP_SLAVE_SIZE_TYPE) >> DMP_SLAVE_SIZE_TYPE_S;
		if (sztype == DMP_SLAVE_SIZE_DESC) {
			uint32_t szdesc = 0;
			erom_desc(dev, eromaddr, 0, &szdesc);
			if (szdesc & DMP_DESC_ADDRSIZE_GT32)
				erom_desc(dev, eromaddr, 0, &skip);
		}
		if (sztype != DMP_SLAVE_SIZE_4K && sztype != DMP_SLAVE_SIZE_8K)
			continue;
		uint32_t stype = (val & DMP_SLAVE_TYPE) >> DMP_SLAVE_TYPE_S;
		if (*regbase == 0 && stype == DMP_SLAVE_TYPE_SLAVE)
			*regbase = val & DMP_SLAVE_ADDR_BASE;
		if (*wrapbase == 0 && stype == wraptype)
			*wrapbase = val & DMP_SLAVE_ADDR_BASE;
	} while (*regbase == 0 || *wrapbase == 0);
	return 0;
}

static int erom_scan(Cyw43455* dev) {
	uint32_t eromaddr = 0, val = 0;
	int r = cyw_bp_read32(dev, SI_ENUM_BASE + CC_EROMPTR, &eromaddr);
	if (r)
		return r;
	uint8_t type = 0;
	/* the ROM is a few hundred words; a bound against a garbage pointer */
	for (int guard = 0; type != DMP_DESC_EOT && guard < 1024; guard++) {
		r = erom_desc(dev, &eromaddr, &type, &val);
		if (r)
			return r;
		if (!(val & DMP_DESC_VALID) || type == DMP_DESC_EMPTY || type != DMP_DESC_COMPONENT)
			continue;
		uint16_t id = (uint16_t)((val & DMP_COMP_PARTNUM) >> DMP_COMP_PARTNUM_S);

		/* the second half of a component descriptor */
		r = erom_desc(dev, &eromaddr, &type, &val);
		if (r)
			return r;
		if ((val & DMP_DESC_TYPE_MSK) != DMP_DESC_COMPONENT)
			return SDIO_ERR_IO;
		uint32_t nmw = (val & DMP_COMP_NUM_MWRAP) >> DMP_COMP_NUM_MWRAP_S;
		uint32_t nsw = (val & DMP_COMP_NUM_SWRAP) >> DMP_COMP_NUM_SWRAP_S;
		uint8_t rev = (uint8_t)((val & DMP_COMP_REVISION) >> DMP_COMP_REVISION_S);
		if (nmw + nsw == 0 && id != BCMA_CORE_PMU && id != BCMA_CORE_GCI)
			continue;

		uint32_t base = 0, wrap = 0;
		r = erom_regaddr(dev, &eromaddr, &base, &wrap);
		if (r < 0)
			return r;
		if (r > 0)
			continue;
		if (dev->ncores >= CYW_MAX_CORES)
			break;
		CywCore* c = &dev->cores[dev->ncores++];
		c->id = id;
		c->rev = rev;
		c->base = base;
		c->wrap = wrap;
	}
	return SDIO_OK;
}

/*
 * @brief cyw_chip_attach -- read the chip id from chipcommon and list the cores
 * from the enumeration ROM 
 */
int cyw_chip_attach(Cyw43455* dev) {
	uint32_t id = 0;
	int r = cyw_bp_read32(dev, SI_ENUM_BASE + CC_CHIPID, &id);
	if (r || id == 0xFFFFFFFFu) {
		AuSdioLog("[cyw43455]: chip id read failed (%d, %x) \r\n", (int64_t)r, (uint64_t)id);
		return r ? r : SDIO_ERR_IO;
	}
	dev->chip = (uint16_t)(id & CID_ID_MASK);
	dev->chiprev = (uint8_t)((id & CID_REV_MASK) >> CID_REV_SHIFT);
	dev->pkg = (uint8_t)((id & CID_PKG_MASK) >> CID_PKG_SHIFT);
	dev->socitype = (uint8_t)((id & CID_TYPE_MASK) >> CID_TYPE_SHIFT);
	AuSdioLog("[cyw43455]: chip id %x: BCM%x/%d, package %d, %d cores, %s backplane \r\n",
			  (uint64_t)id,
			  (uint64_t)dev->chip,
			  (uint64_t)dev->chiprev,
			  (uint64_t)dev->pkg,
			  (uint64_t)((id & CID_CC_MASK) >> CID_CC_SHIFT),
			  dev->socitype == SOCI_AI ? "AXI" : "SB");
	if (dev->socitype != SOCI_AI) {
		AuSdioLog("[cyw43455]: only AXI backplane chips are supported \r\n");
		return SDIO_ERR_NODEV;
	}

	dev->ncores = 0;
	r = erom_scan(dev);
	if (r) {
		AuSdioLog("[cyw43455]: enumeration ROM scan failed (%d) \r\n", (int64_t)r);
		return r;
	}
	for (uint32_t i = 0; i < dev->ncores; i++) {
		CywCore* c = &dev->cores[i];
		AuSdioLog("[cyw43455]:   core %x %s rev %d at %x, wrapper %x \r\n",
				  (uint64_t)c->id,
				  cyw_core_name(c->id),
				  (uint64_t)c->rev,
				  (uint64_t)c->base,
				  (uint64_t)c->wrap);
	}

	/* brcmf_chip_cores_check: a CPU and the 802.11 core; the CR4 runs
	 * from its own TCM, the others need a RAM core */
	const CywCore* cpu = cyw_chip_get_core(dev, BCMA_CORE_ARM_CR4);
	int need_ram = 0;
	if (!cpu) {
		cpu = cyw_chip_get_core(dev, BCMA_CORE_ARM_CM3);
		need_ram = 1;
	}
	if (!cpu || !cyw_chip_get_core(dev, BCMA_CORE_80211) ||
		!cyw_chip_get_core(dev, BCMA_CORE_SDIO_DEV) ||
		(need_ram && !cyw_chip_get_core(dev, BCMA_CORE_INTERNAL_MEM) &&
		 !cyw_chip_get_core(dev, BCMA_CORE_SYS_MEM))) {
		AuSdioLog("[cyw43455]: core list incomplete (cpu, 80211, sdio-dev, ram) \r\n");
		return SDIO_ERR_NODEV;
	}
	return SDIO_OK;
}

/* 
 * Milestone 3: core reset, PMU, RAM (chip.c brcmf_chip_ai_*,
 * brcmf_chip_setup, brcmf_chip_tcm_ramsize, brcmf_chip_sr_capable;
 * sdio.c brcmf_sdio_probe_attach, brcmf_sdio_kso_init)
 */

static uint32_t wrap_rd(Cyw43455* dev, const CywCore* c, uint32_t off) {
	uint32_t v = 0;
	cyw_bp_read32(dev, c->wrap + off, &v);
	return v;
}

static void wrap_wr(Cyw43455* dev, const CywCore* c, uint32_t off, uint32_t v) {
	cyw_bp_write32(dev, c->wrap + off, v);
}

static void cyw_core_disable(Cyw43455* dev, const CywCore* c, uint32_t prereset, uint32_t reset) {
	if (!(wrap_rd(dev, c, BCMA_RESET_CTL) & BCMA_RESET_CTL_RESET)) {
		wrap_wr(dev, c, BCMA_IOCTL, prereset | BCMA_IOCTL_FGC | BCMA_IOCTL_CLK);
		wrap_rd(dev, c, BCMA_IOCTL);
		wrap_wr(dev, c, BCMA_RESET_CTL, BCMA_RESET_CTL_RESET);
		cyw_delay_ms(1);
		for (int i = 0; i < 300 && wrap_rd(dev, c, BCMA_RESET_CTL) != BCMA_RESET_CTL_RESET; i++)
			;
	}
	wrap_wr(dev, c, BCMA_IOCTL, reset | BCMA_IOCTL_FGC | BCMA_IOCTL_CLK);
	wrap_rd(dev, c, BCMA_IOCTL);
}

static void cyw_core_reset(
	Cyw43455* dev, const CywCore* c, uint32_t prereset, uint32_t reset, uint32_t postreset) {
	cyw_core_disable(dev, c, prereset, reset);
	for (int count = 0; wrap_rd(dev, c, BCMA_RESET_CTL) & BCMA_RESET_CTL_RESET; count++) {
		wrap_wr(dev, c, BCMA_RESET_CTL, 0);
		if (count > 50)
			break;
		cyw_delay_ms(1);
	}
	wrap_wr(dev, c, BCMA_IOCTL, postreset | BCMA_IOCTL_CLK);
	wrap_rd(dev, c, BCMA_IOCTL);
}

/* the CR4's tightly coupled memory, summed over its banks */
static uint32_t cyw_tcm_ramsize(Cyw43455* dev, const CywCore* cr4) {
	uint32_t cap = 0, size = 0;
	cyw_core_read32(dev, cr4, ARMCR4_CAP, &cap);
	uint32_t nab = cap & ARMCR4_TCBANB_MASK;
	uint32_t nbb = (cap & ARMCR4_TCBBNB_MASK) >> ARMCR4_TCBBNB_SHIFT;
	for (uint32_t idx = 0; idx < nab + nbb; idx++) {
		uint32_t info = 0;
		cyw_core_write32(dev, cr4, ARMCR4_BANKIDX, idx);
		cyw_core_read32(dev, cr4, ARMCR4_BANKINFO, &info);
		uint32_t blk = ARMCR4_BSZ_MULT;
		if (info & ARMCR4_BLK_1K_MASK)
			blk >>= 3;
		size += ((info & ARMCR4_BSZ_MASK) + 1) * blk;
	}
	return size;
}

/* a core is up: clock on, not forced, out of reset (brcmf_chip_ai_iscoreup) */
static int cyw_core_up(Cyw43455* dev, const CywCore* c) {
	uint32_t io = wrap_rd(dev, c, BCMA_IOCTL);
	uint32_t rst = wrap_rd(dev, c, BCMA_RESET_CTL);
	return (io & (BCMA_IOCTL_FGC | BCMA_IOCTL_CLK)) == BCMA_IOCTL_CLK &&
		   !(rst & BCMA_RESET_CTL_RESET);
}

/* SOCRAM size (brcmf_chip_socram_ramsize): old cores describe their banks
 * in coreinfo, newer ones per bank in bankinfo */
static uint32_t cyw_socram_ramsize(Cyw43455* dev, const CywCore* sr) {
	if (!cyw_core_up(dev, sr))
		cyw_core_reset(dev, sr, 0, 0, 0);
	uint32_t coreinfo = 0, size = 0;
	cyw_core_read32(dev, sr, SOCRAM_COREINFO, &coreinfo);
	uint32_t nb = (coreinfo & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT;
	if (sr->rev <= 7 || sr->rev == 12) {
		uint32_t banksize = coreinfo & SRCI_SRBSZ_MASK;
		uint32_t lss = (coreinfo & SRCI_LSS_MASK) >> SRCI_LSS_SHIFT;
		if (lss)
			nb--;
		size = nb * (1u << (banksize + SR_BSZ_BASE));
		if (lss)
			size += 1u << ((lss - 1) + SR_BSZ_BASE);
		return size;
	}
	for (uint32_t i = 0; i < nb; i++) {
		uint32_t info = 0;
		cyw_core_write32(dev, sr, SOCRAM_BANKIDX, i); /* memtype RAM (0) | bank */
		cyw_core_read32(dev, sr, SOCRAM_BANKINFO, &info);
		size += ((info & SOCRAM_BANKINFO_SZMASK) + 1) * SOCRAM_BANKINFO_SZBASE;
	}
	return size;
}

/*
 * @brief cyw_chip_setup -- capabilities, PMU revision, the RAM window, and what
 * brcmf_sdio_probe_attach does after the chip attach: KSO on, an SDIO
 * reset that also resets the WLAN backplane, PMU state reload
 */
int cyw_chip_setup(Cyw43455* dev) {
	const CywCore* cc = cyw_chip_get_core(dev, BCMA_CORE_CHIPCOMMON);
	const CywCore* sd = cyw_chip_get_core(dev, BCMA_CORE_SDIO_DEV);
	const CywCore* cr4 = cyw_chip_get_core(dev, BCMA_CORE_ARM_CR4);
	const CywCore* socram = cyw_chip_get_core(dev, BCMA_CORE_INTERNAL_MEM);
	if (!cc || !sd || (!cr4 && !(dev->cm3 && socram))) {
		CYW_LOG("[cyw43455]: chipcommon, sdio-dev or the CPU's RAM core missing \r\n");
		return SDIO_ERR_NODEV;
	}
	cyw_core_read32(dev, cc, CC_CAPABILITIES, &dev->cc_caps);
	cyw_core_read32(dev, cc, CC_CAPABILITIES_EXT, &dev->cc_caps_ext);
	const CywCore* pmu = cyw_chip_get_core(dev, BCMA_CORE_PMU);
	dev->pmu_base = ((dev->cc_caps_ext & CC_CAP_EXT_AOB_PRESENT) && pmu) ? pmu->base : cc->base;
	dev->pmurev = 0;
	if (dev->cc_caps & CC_CAP_PMU) {
		uint32_t pcap = 0;
		cyw_bp_read32(dev, dev->pmu_base + CC_PMUCAPABILITIES, &pcap);
		dev->pmurev = pcap & PCAP_REV_MASK;
	}

	if (cr4) {
		dev->ramsize = cyw_tcm_ramsize(dev, cr4);
		dev->rambase = CYW4345_RAMBASE;
		dev->srsize = 0;
	} else {
		/* brcmf_chip_get_raminfo, SOCRAM case: RAM from address 0 */
		dev->ramsize = cyw_socram_ramsize(dev, socram);
		dev->rambase = 0;
		/* brcmf_chip_socram_ramsize: the 43430 is assumed save-restore
		 * capable, its top 64 KiB are the SR area */
		dev->srsize = dev->chip == BRCM_CC_43430_CHIP_ID ? CYW43430_SRSIZE : 0;
	}

	/* KSO: keep the SDIO core awake (sdio core rev >= 12) */
	if (sd->rev >= 12) {
		uint8_t v = 0;
		if (!cyw_f1_readb(dev, SBSDIO_FUNC1_SLEEPCSR, &v) && !(v & SBSDIO_FUNC1_SLEEPCSR_KSO))
			cyw_f1_writeb(dev, SBSDIO_FUNC1_SLEEPCSR, v | SBSDIO_FUNC1_SLEEPCSR_KSO);
	}
	/* an SDIO card reset also resets the WLAN backplane */
	uint8_t cardctrl = 0;
	if (!AuSdioReadByte(&dev->card, 0, SDIO_CCCR_BRCM_CARDCTRL, &cardctrl))
		AuSdioWriteByte(
			&dev->card, 0, SDIO_CCCR_BRCM_CARDCTRL, cardctrl | SDIO_CCCR_BRCM_CARDCTRL_WLANRESET);
	/* a backplane reset reloads the PMU state */
	uint32_t pmuctl = 0;
	if (!cyw_bp_read32(dev, dev->pmu_base + CC_PMUCONTROL, &pmuctl))
		cyw_bp_write32(dev,
					   dev->pmu_base + CC_PMUCONTROL,
					   pmuctl | (CC_PMU_CTL_RES_RELOAD << CC_PMU_CTL_RES_SHIFT));

	CYW_LOG("[cyw43455]: cc caps %x ext %x, pmu rev %d, RAM %x + %d KiB \r\n",
			(uint64_t)dev->cc_caps,
			(uint64_t)dev->cc_caps_ext,
			(uint64_t)dev->pmurev,
			(uint64_t)dev->rambase,
			(uint64_t)(dev->ramsize >> 10));
	if (!dev->ramsize) {
		CYW_LOG("[cyw43455]: the chip reports no RAM (%s) \r\n", cr4 ? "CR4 TCM" : "SOCRAM");
		return SDIO_ERR_IO;
	}
	return SDIO_OK;
}

/*
 * @brief brcmf_chip_cr4_set_passive: ARM halted in reset, 802.11 core disabled.
 * brcmf_chip_cm3_set_passive: CM3 disabled, 802.11 core reset with its
 * PHY clock, SOCRAM reset; on the 43430 the remap of bank 3 is turned off
 */
int cyw_chip_set_passive(Cyw43455* dev) {
	const CywCore* cr4 = cyw_chip_get_core(dev, BCMA_CORE_ARM_CR4);
	if (!cr4) {
		const CywCore* cm3 = cyw_chip_get_core(dev, BCMA_CORE_ARM_CM3);
		const CywCore* d11 = cyw_chip_get_core(dev, BCMA_CORE_80211);
		const CywCore* sr = cyw_chip_get_core(dev, BCMA_CORE_INTERNAL_MEM);
		if (!cm3 || !d11 || !sr)
			return SDIO_ERR_NODEV;
		dev->cm3 = 1;
		cyw_core_disable(dev, cm3, 0, 0);
		cyw_core_reset(dev,
					   d11,
					   D11_BCMA_IOCTL_PHYRESET | D11_BCMA_IOCTL_PHYCLOCKEN,
					   D11_BCMA_IOCTL_PHYCLOCKEN,
					   D11_BCMA_IOCTL_PHYCLOCKEN);
		cyw_core_reset(dev, sr, 0, 0, 0);
		if (dev->chip == BRCM_CC_43430_CHIP_ID) {
			cyw_core_write32(dev, sr, SOCRAM_BANKIDX, 3);
			cyw_core_write32(dev, sr, SOCRAM_BANKPDA, 0);
		}
		return SDIO_OK;
	}
	uint32_t val = wrap_rd(dev, cr4, BCMA_IOCTL) & ARMCR4_BCMA_IOCTL_CPUHALT;
	cyw_core_reset(dev, cr4, val, ARMCR4_BCMA_IOCTL_CPUHALT, ARMCR4_BCMA_IOCTL_CPUHALT);
	for (uint32_t i = 0; i < dev->ncores; i++)
		if (dev->cores[i].id == BCMA_CORE_80211)
			cyw_core_disable(dev,
							 &dev->cores[i],
							 D11_BCMA_IOCTL_PHYRESET | D11_BCMA_IOCTL_PHYCLOCKEN,
							 D11_BCMA_IOCTL_PHYCLOCKEN);
	return SDIO_OK;
}

/*
 * @brief brcmf_chip_cr4_set_active + brcmf_sdio_buscore_activate: clear the SDIO
 * core interrupts, put the reset vector at address 0, let the ARM run
 */
int cyw_chip_set_active(Cyw43455* dev, uint32_t rstvec) {
	const CywCore* cr4 = cyw_chip_get_core(dev, BCMA_CORE_ARM_CR4);
	const CywCore* sd = cyw_chip_get_core(dev, BCMA_CORE_SDIO_DEV);
	if (!cr4 && sd && dev->cm3) {
		/* brcmf_chip_cm3_set_active: SOCRAM must be up; no reset vector,
		 * the CM3 boots from address 0 where the firmware was written */
		const CywCore* cm3 = cyw_chip_get_core(dev, BCMA_CORE_ARM_CM3);
		const CywCore* sr = cyw_chip_get_core(dev, BCMA_CORE_INTERNAL_MEM);
		if (!cm3 || !sr)
			return SDIO_ERR_NODEV;
		if (!cyw_core_up(dev, sr)) {
			CYW_LOG("[cyw43455]: SOCRAM core is down after reset \r\n");
			return SDIO_ERR_IO;
		}
		cyw_core_write32(dev, sd, SD_REG_INTSTATUS, 0xFFFFFFFFu);
		cyw_core_reset(dev, cm3, 0, 0, 0);
		return SDIO_OK;
	}
	if (!cr4 || !sd)
		return SDIO_ERR_NODEV;
	cyw_core_write32(dev, sd, SD_REG_INTSTATUS, 0xFFFFFFFFu);
	uint8_t vec[4];
	cyw_put_le32(vec, rstvec);
	int r = cyw_bp_rw(dev, 1, 0, vec, 4);
	if (r)
		return r;
	cyw_core_reset(dev, cr4, ARMCR4_BCMA_IOCTL_CPUHALT, 0, 0);
	return SDIO_OK;
}

/* brcmf_chip_sr_capable, 4345 case: PMU chipcontrol 3, SR engine bit */
int cyw_chip_sr_capable(Cyw43455* dev) {
	/* the 43430 (and other CM3 chips): no save-restore setup for now; the
	 * firmware runs with the backplane clock kept as it is */
	if (dev->cm3 || dev->pmurev < 17)
		return 0;
	uint32_t v = 0;
	cyw_bp_write32(dev, dev->pmu_base + CC_CHIPCONTROL_ADDR, 3);
	cyw_bp_read32(dev, dev->pmu_base + CC_CHIPCONTROL_DATA, &v);
	return (v & (1u << 2)) != 0;
}
