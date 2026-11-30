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
#ifndef __CYW43455_H__
#define __CYW43455_H__

#include <stdint.h>
#include <Drivers/sdio.h>
#include <Net/wifi.h>
#include <Net/aunet.h>
#include <Sync/spinlock.h>

/*
 * Infineon (Cypress, ex Broadcom) CYW43455 WLAN over SDIO, the FullMAC
 * chip of the Raspberry Pi 5 (and 3B+/4). Register names and the bring-up
 * order follow Linux drivers/net/wireless/broadcom/brcm80211/brcmfmac
 * (ISC licensed): sdio.h, sdio.c, bcmsdh.c, chip.c, include/chipcommon.h,
 * include/brcm_hw_ids.h.
 *
 * SDIO functions: F0 = CCCR, F1 = backplane access (a 32 KiB window onto
 * the chip's AXI bus plus the SBSDIO registers), F2 = WLAN frames.
 */

/* ids */
#define SDIO_VENDOR_ID_BROADCOM			0x02D0
#define SDIO_DEVICE_ID_BROADCOM_4345	0x4345
#define SDIO_DEVICE_ID_BROADCOM_43455	0xA9BF
#define SDIO_DEVICE_ID_BROADCOM_43430	0xA9A6	/* CYW43438, Raspberry Pi 3B / Zero W */
#define BRCM_CC_4345_CHIP_ID			0x4345
#define BRCM_CC_43430_CHIP_ID			43430

#define CYW_FUNC_BUS	1	/* backplane */
#define CYW_FUNC_WLAN	2	/* frames */

/* bcmsdh.c */
#define SDIO_FUNC1_BLOCKSIZE	64
#define SDIO_FUNC2_BLOCKSIZE	512
#define SDIO_WAIT_F2RDY_MS		3000

/* F1 SBSDIO registers (CMD52 on function 1) */
#define SBSDIO_DEVICE_CTL			0x10009
#define SBSDIO_FUNC1_SBADDRLOW		0x1000A
#define SBSDIO_FUNC1_SBADDRMID		0x1000B
#define SBSDIO_FUNC1_SBADDRHIGH		0x1000C
#define SBSDIO_FUNC1_FRAMECTRL		0x1000D
#define SBSDIO_FUNC1_CHIPCLKCSR		0x1000E
#define SBSDIO_FUNC1_SDIOPULLUP		0x1000F
#define SBSDIO_FUNC1_WAKEUPCTRL		0x1001E
#define SBSDIO_FUNC1_SLEEPCSR		0x1001F

/* backplane window: F1 addresses below 0x8000 hit the window, bit 15
 * selects 32-bit access */
#define SBSDIO_SB_OFT_ADDR_MASK		0x07FFF
#define SBSDIO_SB_OFT_ADDR_LIMIT	0x08000
#define SBSDIO_SB_ACCESS_2_4B_FLAG	0x08000
#define SBSDIO_SBWINDOW_MASK		0xFFFF8000u

/* SBSDIO_FUNC1_CHIPCLKCSR */
#define SBSDIO_FORCE_ALP			0x01
#define SBSDIO_FORCE_HT				0x02
#define SBSDIO_FORCE_ILP			0x04
#define SBSDIO_ALP_AVAIL_REQ		0x08
#define SBSDIO_HT_AVAIL_REQ			0x10
#define SBSDIO_FORCE_HW_CLKREQ_OFF	0x20
#define SBSDIO_ALP_AVAIL			0x40
#define SBSDIO_HT_AVAIL				0x80
#define SBSDIO_AVBITS				(SBSDIO_HT_AVAIL | SBSDIO_ALP_AVAIL)
/* sdio.c PMU_MAX_TRANSITION_DLY */
#define CYW_PMU_TRANSITION_MS		1000

/* Broadcom vendor CCCR registers */
#define SDIO_CCCR_BRCM_CARDCAP			0xF0
#define SDIO_CCCR_BRCM_CARDCTRL			0xF1
#define  SDIO_CCCR_BRCM_CARDCTRL_WLANRESET 0x02
#define SDIO_CCCR_BRCM_SEPINT			0xF2

/* chip common core, at the enumeration base */
#define SI_ENUM_BASE		0x18000000u
#define CC_CHIPID			0x00
#define CC_EROMPTR			0xFC
#define CID_ID_MASK			0x0000FFFFu
#define CID_REV_MASK		0x000F0000u
#define CID_REV_SHIFT		16
#define CID_PKG_MASK		0x00F00000u
#define CID_PKG_SHIFT		20
#define CID_CC_MASK			0x0F000000u
#define CID_CC_SHIFT		24
#define CID_TYPE_MASK		0xF0000000u
#define CID_TYPE_SHIFT		28
#define SOCI_SB				0
#define SOCI_AI				1

/* core ids (include/linux/bcma/bcma.h) */
#define BCMA_CORE_CHIPCOMMON	0x800
#define BCMA_CORE_INTERNAL_MEM	0x80E
#define BCMA_CORE_80211			0x812
#define BCMA_CORE_PMU			0x827
#define BCMA_CORE_SDIO_DEV		0x829
#define BCMA_CORE_ARM_CM3		0x82A
#define BCMA_CORE_ARM_CR4		0x83E
#define BCMA_CORE_GCI			0x840
#define BCMA_CORE_SYS_MEM		0x849

/* AXI enumeration ROM descriptors (chip.c) */
#define DMP_DESC_TYPE_MSK		0x0000000Fu
#define DMP_DESC_EMPTY			0x00000000u
#define DMP_DESC_VALID			0x00000001u
#define DMP_DESC_COMPONENT		0x00000001u
#define DMP_DESC_MASTER_PORT	0x00000003u
#define DMP_DESC_ADDRESS		0x00000005u
#define DMP_DESC_ADDRSIZE_GT32	0x00000008u
#define DMP_DESC_EOT			0x0000000Fu
#define DMP_COMP_PARTNUM		0x000FFF00u
#define DMP_COMP_PARTNUM_S		8
#define DMP_COMP_REVISION		0xFF000000u
#define DMP_COMP_REVISION_S		24
#define DMP_COMP_NUM_SWRAP		0x00F80000u
#define DMP_COMP_NUM_SWRAP_S	19
#define DMP_COMP_NUM_MWRAP		0x0007C000u
#define DMP_COMP_NUM_MWRAP_S	14
#define DMP_SLAVE_ADDR_BASE		0xFFFFF000u
#define DMP_SLAVE_TYPE			0x000000C0u
#define DMP_SLAVE_TYPE_S		6
#define DMP_SLAVE_TYPE_SLAVE	0
#define DMP_SLAVE_TYPE_SWRAP	2
#define DMP_SLAVE_TYPE_MWRAP	3
#define DMP_SLAVE_SIZE_TYPE		0x00000030u
#define DMP_SLAVE_SIZE_TYPE_S	4
#define DMP_SLAVE_SIZE_4K		0
#define DMP_SLAVE_SIZE_8K		1
#define DMP_SLAVE_SIZE_DESC		3

/* chipcommon registers (include/chipcommon.h) */
#define CC_CAPABILITIES		0x04
#define CC_CAPABILITIES_EXT	0xAC
#define CC_PMUCONTROL		0x600
#define CC_PMUCAPABILITIES	0x604
#define CC_CHIPCONTROL_ADDR	0x650
#define CC_CHIPCONTROL_DATA	0x654
#define CC_CAP_PMU			0x10000000u
#define CC_CAP_EXT_AOB_PRESENT 0x00000040u
#define PCAP_REV_MASK		0x000000FFu
#define CC_PMU_CTL_RES_SHIFT 13
#define CC_PMU_CTL_RES_RELOAD 0x2

/* AXI wrapper registers (bcma_regs.h) */
#define BCMA_IOCTL			0x0408
#define  BCMA_IOCTL_CLK		0x0001
#define  BCMA_IOCTL_FGC		0x0002
#define BCMA_RESET_CTL		0x0800
#define  BCMA_RESET_CTL_RESET 0x0001

/* core specific IOCTL bits (chip.c) */
#define ARMCR4_BCMA_IOCTL_CPUHALT	0x0020
#define D11_BCMA_IOCTL_PHYCLOCKEN	0x0004
#define D11_BCMA_IOCTL_PHYRESET		0x0008

/* ARM CR4 core registers: TCM bank layout */
#define ARMCR4_CAP			0x04
#define ARMCR4_BANKIDX		0x40
#define ARMCR4_BANKINFO		0x44
#define ARMCR4_TCBBNB_MASK	0xF0
#define ARMCR4_TCBBNB_SHIFT	4
#define ARMCR4_TCBANB_MASK	0x0F
#define ARMCR4_BSZ_MASK		0x7F
#define ARMCR4_BSZ_MULT		8192
#define ARMCR4_BLK_1K_MASK	0x200
#define CYW4345_RAMBASE		0x198000u

/* SOCRAM core (struct sbsocramregs), the RAM of the CM3 chips: the
 * firmware runs from it at address 0 (brcmf_chip_socram_ramsize) */
#define SOCRAM_COREINFO			0x00
#define SOCRAM_BANKIDX			0x10
#define SOCRAM_BANKINFO			0x40
#define SOCRAM_BANKPDA			0x44
#define SRCI_SRNB_MASK			0xF0
#define SRCI_SRNB_SHIFT			4
#define SRCI_SRBSZ_MASK			0x0F
#define SRCI_LSS_MASK			0x00F00000
#define SRCI_LSS_SHIFT			20
#define SR_BSZ_BASE				14
#define SOCRAM_BANKINFO_SZMASK	0x7F
#define SOCRAM_BANKINFO_SZBASE	8192
/* the 43430 keeps 64 KiB at the top of RAM for save-restore */
#define CYW43430_SRSIZE			(64u * 1024u)

/* SDIO device core registers (struct sdpcmd_regs) */
#define SD_REG_INTSTATUS		0x20
#define SD_REG_HOSTINTMASK		0x24
#define SD_REG_TOSBMAILBOX		0x40
#define SD_REG_TOHOSTMAILBOX	0x44
#define SD_REG_TOSBMAILBOXDATA	0x48
#define SD_REG_TOHOSTMAILBOXDATA 0x4C

/* intstatus bits */
#define I_HMB_SW_MASK		0x000000F0u
#define I_HMB_FC_STATE		(1u << 4)
#define I_HMB_FC_CHANGE		(1u << 5)
#define I_HMB_FRAME_IND		(1u << 6)
#define I_HMB_HOST_INT		(1u << 7)
#define I_CHIPACTIVE		(1u << 29)
#define HOSTINTMASK			(I_HMB_SW_MASK | I_CHIPACTIVE)

/* to-dongle mailbox */
#define SMB_NAK				(1u << 0)
#define SMB_INT_ACK			(1u << 1)
#define SMB_DATA_VERSION_SHIFT 16
/* to-host mailbox data */
#define HMB_DATA_NAKHANDLED	0x0001
#define HMB_DATA_DEVREADY	0x0002
#define HMB_DATA_FC			0x0004
#define HMB_DATA_FWREADY	0x0008
#define HMB_DATA_FWHALT		0x0010
#define HMB_DATA_VERSION_MASK 0x00FF0000u
#define HMB_DATA_VERSION_SHIFT 16

/* more F1 registers and bits (sdio.c, sdio.h) */
#define SBSDIO_WATERMARK			0x10008
#define SBSDIO_FUNC1_RFRAMEBCLO		0x1001B
#define SBSDIO_FUNC1_RFRAMEBCHI		0x1001C
#define SBSDIO_FUNC1_MESBUSYCTRL	0x1001D
#define SBSDIO_DEVCTL_F2WM_ENAB		0x10
#define SBSDIO_MESBUSYCTRL_ENAB		0x80
#define SFC_RF_TERM					(1u << 0)
#define SBSDIO_FUNC1_SLEEPCSR_KSO	0x01
#define SBSDIO_FUNC1_WCTRL_HTWAIT_SHIFT 1
#define SDIO_CCCR_BRCM_CARDCAP_CMD14_SUPPORT 0x02
#define SDIO_CCCR_BRCM_CARDCAP_CMD14_EXT 0x04
#define CY_43455_F2_WATERMARK		0x60
#define DEFAULT_F2_WATERMARK		0x08
#define CY_43455_MESBUSYCTRL		(0x50 | SBSDIO_MESBUSYCTRL_ENAB)

/* SDPCM framing (sdio.c) */
#define SDPCM_PROT_VERSION		4
#define SDPCM_HWHDR_LEN			4
#define SDPCM_SWHDR_LEN			8
#define SDPCM_HDRLEN			(SDPCM_HWHDR_LEN + SDPCM_SWHDR_LEN)
#define SDPCM_CONTROL_CHANNEL	0
#define SDPCM_EVENT_CHANNEL		1
#define SDPCM_DATA_CHANNEL		2
#define SDPCM_GLOM_CHANNEL		3
#define CYW_FIRSTREAD			64
#define CYW_MAX_RX_DATASZ		2048
#define CYW_HEAD_ALIGN			4

/* sdpcm_shared (end of RAM) and the firmware console */
#define SDPCM_SHARED_VERSION_MASK 0x00FF
#define SDPCM_SHARED_ASSERT		0x0200
#define SDPCM_SHARED_TRAP		0x0400

/* BCDC (bcdc.c) */
#define BCDC_DCMD_ERROR			0x01
#define BCDC_DCMD_SET			0x02
#define BCDC_DCMD_ID_SHIFT		16
#define BCDC_HEADER_LEN			4
#define CYW_DCMD_MAXLEN			8192
#define CYW_TX_IOCTL_MAX		1518

/* dongle commands (fwil.h) */
#define BRCMF_C_UP				2
#define BRCMF_C_DOWN			3
#define BRCMF_C_GET_VAR			262
#define BRCMF_C_SET_VAR			263

/* events (fweh.h) */
#define ETH_P_LINK_CTL			0x886C
#define BCMILCP_BCM_SUBTYPE_EVENT 1
#define BRCMF_E_SET_SSID		0
#define BRCMF_E_DEAUTH			5
#define BRCMF_E_DEAUTH_IND		6
#define BRCMF_E_DISASSOC_IND	12
#define BRCMF_E_LINK			16
#define BRCMF_E_PSK_SUP			46
#define BRCMF_E_IF				54
#define BRCMF_E_ESCAN_RESULT	69
#define BRCMF_E_STATUS_SUCCESS	0
#define BRCMF_E_STATUS_PARTIAL	8
#define CYW_EVENT_MASK_LEN		24	/* DIV_ROUND_UP(BRCMF_E_LAST 191, 8) */

/* joining (fwil.h, brcmu_wifi.h, fwil_types.h) */
#define BRCMF_C_SET_INFRA		20
#define BRCMF_C_SET_SSID		26
#define BRCMF_C_DISASSOC		52
#define BRCMF_C_GET_RSSI		127
#define WPA_AUTH_DISABLED		0x0000
#define WPA2_AUTH_PSK			0x0080
#define TKIP_ENABLED			0x0002
#define AES_ENABLED				0x0004
#define CRYPTO_ALGO_TKIP		2
#define CRYPTO_ALGO_AES_CCM		4
/* RSN cipher suite types (00-0F-AC-n) */
#define RSN_CIPHER_TKIP			2
#define RSN_CIPHER_CCMP			4
#define BRCMF_PRIMARY_KEY		(1u << 1)
#define BRCMF_E_STATUS_FAIL		1
#define BRCMF_E_STATUS_TIMEOUT	2
#define BRCMF_E_STATUS_NO_NETWORKS 3
#define BRCMF_EVENT_MSG_LINK	0x01
#define WLAN_REASON_DEAUTH_LEAVING 3
#define WSEC_KEY_SIZE			164	/* struct brcmf_wsec_key_le */

/* data path */
#define BCDC_PROTO_VER			2
#define BCDC_FLAG_VER_SHIFT		4
#define ETH_P_PAE				0x888E
#define CYW_ETH_MAX				1518
#define CYW_TXQ_SLOTS			8
#define CYW_RXQ_SLOTS			16

/* escan (fwil_types.h, cfg80211.h) */
#define BRCMF_ESCAN_REQ_VERSION	1
#define WL_ESCAN_ACTION_START	1
#define DOT11_BSSTYPE_ANY		2

/* CLM blob download (fwil_types.h) */
#define CLM_CHUNK_LEN			1400
#define DLOAD_HANDLER_VER		1
#define DLOAD_FLAG_VER_SHIFT	12
#define DL_BEGIN				0x0002
#define DL_END					0x0004
#define DL_TYPE_CLM				2

/* firmware files packed by build_rpi5.sh / build_rpi3.sh (8.3 names: the
 * FAT root has no long names), one set per chip */
#define CYW_FW_PATH		"/cyw43455.bin"
#define CYW_CLM_PATH	"/cyw43455.clm"
#define CYW_NVRAM_PATH	"/cyw43455.txt"
#define CYW43430_FW_PATH	"/cyw43430.bin"
#define CYW43430_CLM_PATH	"/cyw43430.clm"
#define CYW43430_NVRAM_PATH	"/cyw43430.txt"

#define CYW_MAX_CORES	16
#define CYW_MAX_BSS		32

typedef struct _cyw_core_ {
	uint16_t id;
	uint8_t rev;
	uint32_t base;	/* core registers */
	uint32_t wrap;	/* AXI wrapper */
} CywCore;

/* one network seen by a scan */
typedef struct _cyw_bss_ {
	uint8_t bssid[6];
	uint8_t ssid_len;
	char ssid[33];
	uint8_t channel;
	uint16_t chanspec;
	int16_t rssi;
	uint8_t security;	/* WIFI_SEC_* */
	uint8_t rsn_group;	/* group cipher of its RSN IE (RSN_CIPHER_*), 0 = none */
	uint8_t rsn_ccmp;	/* CCMP among its pairwise ciphers */
} CywBss;

/* a queued Ethernet frame */
typedef struct _cyw_frame_ {
	uint16_t len;
	uint8_t data[CYW_ETH_MAX];
} CywFrame;

/* requests from the ioctls, served by the driver thread */
typedef struct _cyw_request_ {
	int scan;
	int connect;
	int disconnect;
	char ssid[33];
	char pass[65];
} CywRequest;

/* WPA2-PSK supplicant state (eapol.c) */
typedef struct _cyw_supp_ {
	int active;				/* a WPA2 join wants a handshake */
	int done;
	uint8_t pmk[32];
	uint8_t ptk[48];		/* KCK 0, KEK 16, TK 32 */
	uint8_t anonce[32];
	uint8_t snonce[32];
	uint8_t replay[8];
	int have_replay;
	int ptk_ok;
	uint8_t eapol_ver;
	uint32_t m1_count;
	/* keys waiting for the thread to install (never from inside a poll) */
	int ptk_pending;
	int gtk_pending;
	uint8_t gtk[32];
	uint8_t gtk_len;
	uint8_t gtk_idx;
	uint8_t gtk_rsc[8];
	int mic_failures;
	/* the RSN IE sent in the association request; message 2 repeats it */
	uint8_t ie[24];
	uint8_t ie_len;
	uint8_t group_cipher;	/* RSN_CIPHER_* */
} CywSupp;

typedef struct _cyw_blob_ {
	uint8_t* data;
	uint32_t len;
} CywBlob;

typedef struct _cyw43455_ {
	AuSdioCard card;
	uint32_t sbwad;			/* current backplane window, ~0 = unknown */
	uint16_t chip;			/* 0x4345 */
	uint8_t chiprev;		/* 6 = 43455 */
	uint8_t pkg;
	uint8_t socitype;
	uint32_t ncores;
	CywCore cores[CYW_MAX_CORES];
	char state[24];			/* last stage reached, for the status line */

	/* chip setup (milestone 3) */
	uint32_t cc_caps;
	uint32_t cc_caps_ext;
	uint32_t pmurev;
	uint32_t pmu_base;
	uint32_t rambase;
	uint32_t ramsize;
	uint32_t srsize;		/* top of RAM kept for save-restore (43430) */
	int cm3;				/* ARM CM3 + SOCRAM (43430), else CR4 + TCM */
	int sr_enabled;
	uint8_t mac[6];
	CywBlob fw, clm, nvram_text;

	/* SDPCM (milestone 4) */
	uint32_t hostintmask;
	uint8_t tx_seq;
	uint8_t tx_max;
	uint8_t rx_seq;
	uint8_t flowcontrol;
	int rxskip;
	int fw_ready;
	uint8_t sdpcm_ver;
	uint32_t console_addr;
	uint32_t console_buf;
	uint32_t console_size;
	uint32_t console_last;
	uint8_t* console_copy;
	int ctl_ready;			/* a control frame waits in ctl_buf */
	uint32_t ctl_len;
	uint16_t reqid;
	uint32_t rx_frames, rx_events, rx_data, rx_errors;

	/* scan (milestone 5) */
	int scan_done;
	uint16_t scan_sync;
	uint32_t nbss;
	CywBss bss[CYW_MAX_BSS];
	int link_up;

	/* join (milestone 6) */
	char wstate[16];		/* WifiStatus.state */
	char detail[48];
	char ssid[33];
	uint8_t ssid_len;
	uint8_t bssid[6];
	uint8_t security;
	int assoc_status;		/* SET_SSID result, -1 = none yet */
	int connected;			/* port open: data flows */
	uint32_t lost_reason;	/* DEAUTH/DISASSOC reason, 0 = none */
	int lost;
	int32_t rssi;
	CywSupp supp;
	/* rejoin after a lost link: the last network that worked (RAM only) */
	char rejoin_ssid[33];
	char rejoin_pass[65];
	int rejoin_left;
	int join_retrying;		/* another attempt follows: no "failed" status yet */
	uint64_t rejoin_at;

	/* the network interface (milestone 7) */
	AuVFSNode* nic;
	AuNetworkDevice* ndev;
	Spinlock* lock;			/* requests, published state, queues */
	CywRequest req;
	WifiScanResult pub_scan;
	WifiStatus pub_status;
	uint32_t txq_head, txq_tail;
	uint32_t rxq_head, rxq_tail;
	uint32_t tx_drops, rx_drops;
	uint64_t last_traffic_ms;
} Cyw43455;

/* sdio_bus.c: function 1 registers and the backplane */
int cyw_f1_readb(Cyw43455* dev, uint32_t addr, uint8_t* out);
int cyw_f1_writeb(Cyw43455* dev, uint32_t addr, uint8_t value);
int cyw_bp_read32(Cyw43455* dev, uint32_t addr, uint32_t* out);
int cyw_bp_write32(Cyw43455* dev, uint32_t addr, uint32_t value);
int cyw_bp_rw(Cyw43455* dev, int write, uint32_t addr, uint8_t* buf, uint32_t len);
int cyw_bus_init(Cyw43455* dev);
int cyw_clock_alp(Cyw43455* dev);

int cyw_core_read32(Cyw43455* dev, const CywCore* core, uint32_t off, uint32_t* out);
int cyw_core_write32(Cyw43455* dev, const CywCore* core, uint32_t off, uint32_t value);
int cyw_f2_read(Cyw43455* dev, uint8_t* buf, uint32_t len);
int cyw_f2_write(Cyw43455* dev, uint8_t* buf, uint32_t len);
int cyw_clk_request(Cyw43455* dev, int alp_only);
int cyw_clk_release(Cyw43455* dev);

/* chip.c: chip id, the core list, core reset, RAM */
int cyw_chip_attach(Cyw43455* dev);
int cyw_chip_setup(Cyw43455* dev);
int cyw_chip_set_passive(Cyw43455* dev);
int cyw_chip_set_active(Cyw43455* dev, uint32_t rstvec);
int cyw_chip_sr_capable(Cyw43455* dev);
const CywCore* cyw_chip_get_core(Cyw43455* dev, uint16_t id);
const char* cyw_core_name(uint16_t id);

/* fw.c: firmware files, NVRAM, download */
int cyw_load_file(const char* path, CywBlob* out);
void cyw_free_blob(CywBlob* b);
void cyw_board_mac(uint8_t mac[6]);
int cyw_download(Cyw43455* dev);

/* sdpcm.c: F2 bring-up, frames, firmware console */
int cyw_sdpcm_start(Cyw43455* dev);
int cyw_poll(Cyw43455* dev);
int cyw_send_ctrl(Cyw43455* dev, const uint8_t* msg, uint32_t len);
uint8_t* cyw_ctl_buffer(void);
void cyw_console_poll(Cyw43455* dev);
void cyw_check_trap(Cyw43455* dev);

/* bcdc.c: dongle commands and iovars */
int cyw_dcmd(Cyw43455* dev, uint32_t cmd, void* buf, uint32_t len, int set, int32_t* fwerr);
int cyw_iovar_get(Cyw43455* dev, const char* name, void* data, uint32_t len);
int cyw_iovar_set(Cyw43455* dev, const char* name, const void* data, uint32_t len);
int cyw_iovar_set_int(Cyw43455* dev, const char* name, uint32_t value);
int cyw_iovar_get_int(Cyw43455* dev, const char* name, uint32_t* value);
int cyw_cmd_set_int(Cyw43455* dev, uint32_t cmd, uint32_t value);

int cyw_send_data(Cyw43455* dev, const uint8_t* eth, uint32_t len);
int cyw_tx_ready(Cyw43455* dev);

/* wlan.c: firmware setup, events, scan */
int cyw_wlan_init(Cyw43455* dev);
int cyw_wlan_scan(Cyw43455* dev, uint32_t timeout_ms);
void cyw_event_rx(Cyw43455* dev, uint8_t* frame, uint32_t len);
const char* cyw_security_name(uint8_t security);

/* join.c: connect, disconnect, link state */
int cyw_join(Cyw43455* dev, const char* ssid, const char* pass);
int cyw_join_retry(Cyw43455* dev, const char* ssid, const char* pass);
void cyw_rejoin_poll(Cyw43455* dev);
void cyw_rejoin_forget(Cyw43455* dev);
void cyw_leave(Cyw43455* dev, const char* why);
void cyw_link_watch(Cyw43455* dev);
void cyw_set_status(Cyw43455* dev, const char* state, const char* detail);
int cyw_install_key(Cyw43455* dev, int pairwise, int index, const uint8_t* key, uint32_t len, uint32_t algo,
	const uint8_t* rsc);

/* eapol.c: WPA2-PSK 4-way and group handshakes */
int cyw_supp_start(Cyw43455* dev, const char* pass);
void cyw_supp_rx(Cyw43455* dev, const uint8_t* eth, uint32_t len);
int cyw_rsn_ie(uint8_t* out, uint8_t group);

/* net.c: wlan0, ioctls, frame queues */
int cyw_net_register(Cyw43455* dev);
void cyw_net_rx(Cyw43455* dev, const uint8_t* eth, uint32_t len);
void cyw_net_deliver(Cyw43455* dev);
int cyw_net_tx_pump(Cyw43455* dev);
int cyw_net_take_request(Cyw43455* dev, CywRequest* out);
void cyw_net_publish_scan(Cyw43455* dev, int scanning);
void cyw_net_wake(void);

/* main.c: time, waiting on the driver thread, one service pass */
void cyw_service(Cyw43455* dev);
void cyw_delay_ms(uint32_t ms);
uint64_t cyw_now_ms(void);
void cyw_sleep_ms(uint32_t ms);

/* log to the debug UART only (the driver thread prints a lot; the kernel
 * console belongs to the desktop by then); at most 7 values per call
 * (the kernel printers misread arguments passed on the stack) */
#define CYW_LOG(...) UARTDebugOut(__VA_ARGS__)

static inline uint16_t cyw_le16(const uint8_t* p) {
	return (uint16_t)(p[0] | (p[1] << 8));
}
static inline uint32_t cyw_le32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint32_t cyw_be32(const uint8_t* p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline uint16_t cyw_be16(const uint8_t* p) {
	return (uint16_t)((p[0] << 8) | p[1]);
}
static inline void cyw_put_le16(uint8_t* p, uint16_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}
static inline void cyw_put_le32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

#endif
