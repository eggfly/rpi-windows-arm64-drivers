/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Synopsys DesignWare HS OTG ("DWC2") register map, host-mode subset.
 *
 * Derived from FreeBSD sys/dev/usb/controller/dwc_otgreg.h
 * (freebsd-src main, fetched 2026-11-30): offsets and bit values were taken
 * from that file; names were shortened (DOTG_ prefix -> DWC2_) and the
 * device-mode registers were left out. See ../NOTICE.md.
 *
 * Copyright (c) 2010,2011 Aleksandr Rybalko. All rights reserved.
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#pragma once

/* ---- core global registers ---- */
#define DWC2_GOTGCTL            0x0000
#define DWC2_GOTGINT            0x0004
#define DWC2_GAHBCFG            0x0008
#define DWC2_GUSBCFG            0x000C
#define DWC2_GRSTCTL            0x0010
#define DWC2_GINTSTS            0x0014
#define DWC2_GINTMSK            0x0018
#define DWC2_GRXSTSR            0x001C
#define DWC2_GRXSTSP            0x0020
#define DWC2_GRXFSIZ            0x0024
#define DWC2_GNPTXFSIZ          0x0028
#define DWC2_GNPTXSTS           0x002C
#define DWC2_GSNPSID            0x0040
#define DWC2_GHWCFG1            0x0044
#define DWC2_GHWCFG2            0x0048
#define DWC2_GHWCFG3            0x004C
#define DWC2_GHWCFG4            0x0050
#define DWC2_GLPMCFG            0x0054
#define DWC2_GDFIFOCFG          0x005C
#define DWC2_HPTXFSIZ           0x0100

/* ---- host-mode registers ---- */
#define DWC2_HCFG               0x0400
#define DWC2_HFIR               0x0404
#define DWC2_HFNUM              0x0408
#define DWC2_HPTXSTS            0x0410
#define DWC2_HAINT              0x0414
#define DWC2_HAINTMSK           0x0418
#define DWC2_HPRT               0x0440

/* per host channel n (0..15), 32-byte stride */
#define DWC2_HCCHAR(n)          (0x0500 + 32 * (n))
#define DWC2_HCSPLT(n)          (0x0504 + 32 * (n))
#define DWC2_HCINT(n)           (0x0508 + 32 * (n))
#define DWC2_HCINTMSK(n)        (0x050C + 32 * (n))
#define DWC2_HCTSIZ(n)          (0x0510 + 32 * (n))
#define DWC2_HCDMA(n)           (0x0514 + 32 * (n))
#define DWC2_HCDMAB(n)          (0x051C + 32 * (n))

#define DWC2_PCGCCTL            0x0E00
/* data FIFO n (slave mode): 4 KB windows from 0x1000 */
#define DWC2_DFIFO(n)           (0x1000 + 0x1000 * (n))

/* GRXSTSR/GRXSTSP (host mode) */
#define GRXSTS_PKTSTS_MASK      0x001E0000u
#define GRXSTS_PKTSTS_IN_DATA   (2u << 17)
#define GRXSTS_PKTSTS_IN_COMPL  (3u << 17)
#define GRXSTS_PKTSTS_DT_ERROR  (5u << 17)
#define GRXSTS_PKTSTS_HALTED    (7u << 17)
#define GRXSTS_DPID_MASK        0x00018000u
#define GRXSTS_DPID_DATA0       (0u << 15)
#define GRXSTS_BCNT(x)          (((x) >> 4) & 0x7FFu)
#define GRXSTS_CHNUM(x)         ((x) & 15u)

/* GNPTXSTS / HPTXSTS */
#define GNPTXSTS_FSPCAVAIL(x)   ((x) & 0xFFFFu)
#define GNPTXSTS_QSPCAVAIL(x)   (((x) >> 16) & 0xFFu)

/* HCCHAR(n) */
#define HCCHAR_CHENA            (1u << 31)
#define HCCHAR_CHDIS            (1u << 30)
#define HCCHAR_ODDFRM           (1u << 29)
#define HCCHAR_DEVADDR_SHIFT    22
#define HCCHAR_MC_SHIFT         20
#define HCCHAR_EPTYPE_SHIFT     18
#define HCCHAR_EPTYPE_MASK      0x000C0000u
#define HCCHAR_LSPDDEV          (1u << 17)
#define HCCHAR_EPDIR_IN         (1u << 15)
#define HCCHAR_EPNUM_SHIFT      11
#define HCCHAR_MPS_MASK         0x000007FFu

/* HCSPLT(n) */
#define HCSPLT_SPLTENA          (1u << 31)
#define HCSPLT_COMPSPLT         (1u << 16)
#define HCSPLT_XACTPOS_SHIFT    14
#define HCSPLT_XACTPOS_MASK     0x0000C000u
#define HCSPLT_XACTPOS_ALL      3u
#define HCSPLT_HUBADDR_SHIFT    7
#define HCSPLT_PRTADDR_SHIFT    0

/* HCINT(n) / HCINTMSK(n) */
#define HCINT_DATATGLERR        (1u << 10)
#define HCINT_FRMOVRUN          (1u << 9)
#define HCINT_BBLERR            (1u << 8)
#define HCINT_XACTERR           (1u << 7)
#define HCINT_NYET              (1u << 6)
#define HCINT_ACK               (1u << 5)
#define HCINT_NAK               (1u << 4)
#define HCINT_STALL             (1u << 3)
#define HCINT_AHBERR            (1u << 2)
#define HCINT_CHHLTD            (1u << 1)
#define HCINT_XFERCOMPL         (1u << 0)
/* not a hardware bit: "data of this channel was consumed" (as in FreeBSD) */
#define HCINT_SOFTWARE_ONLY     (1u << 20)
#define HCINT_ERRORS            (HCINT_BBLERR | HCINT_XACTERR)
#define HCINT_RETRY             (HCINT_DATATGLERR | HCINT_FRMOVRUN | HCINT_NAK)
#define HCINT_DEFAULT_MASK      (HCINT_STALL | HCINT_BBLERR | HCINT_XACTERR | HCINT_NAK | \
                                 HCINT_ACK | HCINT_NYET | HCINT_CHHLTD | HCINT_FRMOVRUN | \
                                 HCINT_DATATGLERR)

/* HCTSIZ(n) */
#define HCTSIZ_PID_SHIFT        29
#define HCTSIZ_PID_DATA0        0u
#define HCTSIZ_PID_DATA2        1u
#define HCTSIZ_PID_DATA1        2u
#define HCTSIZ_PID_SETUP        3u
#define HCTSIZ_PKTCNT_SHIFT     19
#define HCTSIZ_XFERSIZE_SHIFT   0

/* HFIR */
#define HFIR_FRINT_MASK         0x0000FFFFu

/* GSNPSID: 0x4F54xxxx ("OT" + core release, e.g. 0x4F54280A = 2.80a) */
#define DWC2_SNPSID_MASK        0xFFFF0000u
#define DWC2_SNPSID_OT          0x4F540000u

/* GAHBCFG */
#define GAHBCFG_PTXFEMPLVL      (1u << 8)
#define GAHBCFG_NPTXFEMPLVL     (1u << 7)
#define GAHBCFG_DMAEN           (1u << 5)
#define GAHBCFG_HBSTLEN_SHIFT   1
#define GAHBCFG_HBSTLEN_MASK    0x0000001Eu
#define GAHBCFG_GLBLINTRMSK     (1u << 0)

/* GUSBCFG */
#define GUSBCFG_FORCEDEVMODE    (1u << 30)
#define GUSBCFG_FORCEHOSTMODE   (1u << 29)
#define GUSBCFG_TRD_TIM_SHIFT   10
#define GUSBCFG_TRD_TIM_MASK    0x00003C00u
#define GUSBCFG_HNPCAP          (1u << 9)
#define GUSBCFG_SRPCAP          (1u << 8)
#define GUSBCFG_PHYSEL          (1u << 6)
#define GUSBCFG_ULPI_UTMI_SEL   (1u << 4)
#define GUSBCFG_PHYIF           (1u << 3)
#define GUSBCFG_TOUTCAL_MASK    0x00000007u

/* GRSTCTL */
#define GRSTCTL_AHBIDLE         (1u << 31)
#define GRSTCTL_DMAREQ          (1u << 30)
#define GRSTCTL_TXFIFO(n)       (((n) & 31u) << 6)
#define GRSTCTL_TXFFLSH         (1u << 5)
#define GRSTCTL_RXFFLSH         (1u << 4)
#define GRSTCTL_FRMCNTRRST      (1u << 2)
#define GRSTCTL_HSFTRST         (1u << 1)
#define GRSTCTL_CSFTRST         (1u << 0)

/* GINTSTS / GINTMSK (same bit positions) */
#define GINT_WKUPINT            (1u << 31)
#define GINT_SESSREQINT         (1u << 30)
#define GINT_DISCONNINT         (1u << 29)
#define GINT_CONIDSTSCHNG       (1u << 28)
#define GINT_PTXFEMP            (1u << 26)
#define GINT_HCHINT             (1u << 25)
#define GINT_PRTINT             (1u << 24)
#define GINT_INCOMPLP           (1u << 21)
#define GINT_NPTXFEMP           (1u << 5)
#define GINT_RXFLVL             (1u << 4)
#define GINT_SOF                (1u << 3)
#define GINT_OTGINT             (1u << 2)
#define GINT_MODEMIS            (1u << 1)
#define GINTSTS_CURMOD          (1u << 0)   /* 1 = host mode */
/* bits of GINTSTS that are cleared by writing 1 (the rest are cleared at the source) */
#define GINTSTS_W1C_MASK        (GINT_WKUPINT | GINT_SESSREQINT | GINT_DISCONNINT | \
                                 GINT_CONIDSTSCHNG | GINT_INCOMPLP | GINT_SOF | GINT_MODEMIS)

/* GHWCFG2 */
#define GHWCFG2_NUMHSTCHNL(x)   ((((x) >> 14) & 15u) + 1u)
#define GHWCFG2_OTGARCH(x)      (((x) >> 3) & 3u)       /* 0 slave only, 1 ext DMA, 2 int DMA */
#define GHWCFG2_OTGMODE(x)      ((x) & 7u)
#define GHWCFG2_HSPHYTYPE(x)    (((x) >> 6) & 3u)       /* 0 none, 1 UTMI+, 2 ULPI, 3 both */
#define GHWCFG2_FSPHYTYPE(x)    (((x) >> 8) & 3u)
#define GHWCFG2_PERIOSUPPORT    (1u << 18)
#define GHWCFG2_DYNFIFOSIZING   (1u << 19)

/* GHWCFG3: total data FIFO depth in 32-bit words */
#define GHWCFG3_DFIFODEPTH(x)   ((x) >> 16)

/* GHWCFG4 */
/*
 * DESCDMA (scatter/gather DMA present) is not in the FreeBSD header; bit 30
 * is the databook position (also used by Linux hw.h). Diagnostics only.
 */
#define GHWCFG4_DESCDMA         (1u << 30)
#define GHWCFG4_PHYDATAWIDTH(x) (((x) >> 14) & 3u)      /* 0: 8 bit, 1: 16 bit, 2: 8/16 */

/* HCFG */
#define HCFG_FSLSSUPP           (1u << 2)
#define HCFG_FSLSPCLKSEL_MASK   0x00000003u
#define HCFG_FSLSPCLKSEL_30_60  0u              /* UTMI+/ULPI HS PHY clock */
#define HCFG_FSLSPCLKSEL_48     1u

/* HFNUM */
#define HFNUM_FRNUM_MASK        0x0000FFFFu

/* HPRT */
#define HPRT_PRTSPD_SHIFT       17
#define HPRT_PRTSPD_MASK        0x00060000u
#define HPRT_PRTSPD_HIGH        0u
#define HPRT_PRTSPD_FULL        1u
#define HPRT_PRTSPD_LOW         2u
#define HPRT_PRTTSTCTL_MASK     0x0001E000u
#define HPRT_PRTPWR             (1u << 12)
#define HPRT_PRTLNSTS_MASK      0x00000C00u
#define HPRT_PRTRST             (1u << 8)
#define HPRT_PRTSUSP            (1u << 7)
#define HPRT_PRTRES             (1u << 6)
#define HPRT_PRTOVRCURRCHNG     (1u << 5)
#define HPRT_PRTOVRCURRACT      (1u << 4)
#define HPRT_PRTENCHNG          (1u << 3)
#define HPRT_PRTENA             (1u << 2)
#define HPRT_PRTCONNDET         (1u << 1)
#define HPRT_PRTCONNSTS         (1u << 0)
/*
 * HPRT write-1-to-clear bits. PRTENA is one of them: writing 1 disables the
 * port, so every read-modify-write of HPRT must clear all of these first and
 * then OR in only the bits it really wants to clear.
 */
#define HPRT_W1C_ALL            (HPRT_PRTOVRCURRCHNG | HPRT_PRTENCHNG | HPRT_PRTENA | HPRT_PRTCONNDET)
#define HPRT_CHANGE_BITS        (HPRT_PRTOVRCURRCHNG | HPRT_PRTENCHNG | HPRT_PRTCONNDET)
