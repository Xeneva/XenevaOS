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

#ifndef __CODEC_H__
#define __CODEC_H__

#include <stdint.h>

/* ---- verbs (spec 7.3.3): 12 bit verbs take an 8 bit payload, 4 bit
 * verbs (format, amplifier) a 16 bit one ---- */
#define HDA_VERB_GET_PARAM		  0xF0000
#define HDA_VERB_GET_CONN_LIST	  0xF0200
#define HDA_VERB_SET_CONN_SELECT  0x70100
#define HDA_VERB_SET_POWER_STATE  0x70500
#define HDA_VERB_SET_STREAM_CHAN  0x70600
#define HDA_VERB_SET_PIN_CTL	  0x70700
#define HDA_VERB_SET_EAPD_BTL	  0x70C00
#define HDA_VERB_GET_CONFIG_DEF	  0xF1C00
#define HDA_VERB_SET_CONV_CHANS	  0x72D00
#define HDA_VERB_SET_FORMAT		  0x20000
#define HDA_VERB_SET_AMP_GAIN	  0x30000

/* parameters */
#define HDA_PARAM_VENDOR_ID	  0x00
#define HDA_PARAM_REV_ID	  0x02
#define HDA_PARAM_NODE_COUNT  0x04
#define HDA_PARAM_FG_TYPE	  0x05
#define HDA_PARAM_WIDGET_CAPS 0x09
#define HDA_PARAM_PIN_CAPS	  0x0C
#define HDA_PARAM_IN_AMP_CAPS 0x0D
#define HDA_PARAM_CONN_LEN	  0x0E
#define HDA_PARAM_OUT_AMP_CAPS 0x12

/* widget capabilities */
#define HDA_WCAP_TYPE(c)	  (((c) >> 20) & 0xF)
#define HDA_WCAP_IN_AMP		  (1u << 1)
#define HDA_WCAP_OUT_AMP	  (1u << 2)
#define HDA_WCAP_AMP_OVERRIDE (1u << 3)
#define HDA_WCAP_CONN_LIST	  (1u << 8)
#define HDA_WCAP_DIGITAL	  (1u << 9)
#define HDA_WCAP_POWER		  (1u << 10)

enum hda_widget_type {
	HDA_WIDGET_DAC = 0x0,
	HDA_WIDGET_ADC = 0x1,
	HDA_WIDGET_MIXER = 0x2,
	HDA_WIDGET_SELECTOR = 0x3,
	HDA_WIDGET_PIN = 0x4,
	HDA_WIDGET_POWER = 0x5,
	HDA_WIDGET_VOLUME_KNOB = 0x6,
	HDA_WIDGET_BEEP = 0x7,
	HDA_WIDGET_VENDOR = 0xF,
};

/* pin capabilities and pin control */
#define HDA_PINCAP_OUT	(1u << 4)
#define HDA_PINCAP_HP	(1u << 3)
#define HDA_PINCAP_EAPD (1u << 16)
#define HDA_PINCTL_OUT	0x40
#define HDA_PINCTL_HP	0x80

/* configuration default (spec 7.3.3.31) */
#define HDA_CFG_CONNECTIVITY(c) (((c) >> 30) & 0x3) /* 1: nothing attached */
#define HDA_CFG_DEVICE(c)		(((c) >> 20) & 0xF)
#define HDA_DEV_LINE_OUT		0x0
#define HDA_DEV_SPEAKER			0x1
#define HDA_DEV_HP_OUT			0x2

/* amplifier capabilities / set amplifier payload */
#define HDA_AMPCAP_OFFSET(a) ((a) & 0x7F)
#define HDA_AMPCAP_STEPS(a)	 (((a) >> 8) & 0x7F)
#define HDA_AMP_SET_OUT		 (1u << 15)
#define HDA_AMP_SET_IN		 (1u << 14)
#define HDA_AMP_SET_LEFT	 (1u << 13)
#define HDA_AMP_SET_RIGHT	 (1u << 12)
#define HDA_AMP_MUTE		 (1u << 7)

/**
 * @brief HDACodecInitialise -- find the audio function group of the codec
 * at `cad`, every analog output pin with something attached, and a path
 * from each to a DAC; power, route and unmute the paths and put the DACs
 * on the playback stream
 * @return the number of output paths set up
 */
extern int HDACodecInitialise(int cad);

/**
 * @brief HDACodecSetVolume -- output volume of every path, 0..100
 */
extern void HDACodecSetVolume(uint8_t percent);

#endif
