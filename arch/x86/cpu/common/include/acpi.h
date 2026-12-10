/**
 * Copyright (c) 2012 Himanshu Chauhan.
 * All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 * @file acpi.h
 * @author Himanshu Chauhan (hschauhan@nulltrace.org)
 * @brief ACPI parser structure definition.
 */

#ifndef __ACPI_H__
#define __ACPI_H__

#include <vmm_types.h>
#include <vmm_devtree.h>

#define VMM_DEVTREE_MOTHERBOARD_NODE_NAME	"motherboard"
#define VMM_DEVTREE_LAPIC_NODE_PARENT_NAME	"apic"
#define VMM_DEVTREE_LAPIC_PCPU_NODE_FMT		"lapic@%d"
#define VMM_DEVTREE_LAPIC_CPU_ID_ATTR_NAME	"acpi_cpu_id"
#define VMM_DEVTREE_LAPIC_LAPIC_ID_ATTR_NAME	"lapic_id"
#define VMM_DEVTREE_IOAPIC_NODE_FMT		"ioapic@%d"
#define VMM_DEVTREE_IOAPIC_PADDR_ATTR_NAME	"phys_addr"
#define VMM_DEVTREE_IOAPIC_GINT_BASE_ATTR_NAME	"gint_base"
#define VMM_DEVTREE_NR_IOAPIC_ATTR_NAME		"nr_ioapic"
#define VMM_DEVTREE_NR_LAPIC_ATTR_NAME		"nr_lapic"
#define VMM_DEVTREE_NR_HPET_ATTR_NAME		"nr_hpet"
#define VMM_DEVTREE_HPET_NODE_FMT		"hpet@%d"
#define VMM_DEVTREE_HPET_PADDR_ATTR_NAME	"phys_addr"
#define VMM_DEVTREE_HPET_ID_ATTR_NAME		"id"

struct acpi_search_area {
	char *area_name;
	physical_addr_t phys_start;
	physical_addr_t phys_end;
};

extern struct acpi_search_area acpi_areas[];

#define RSDP_SIGN_LEN		8
#define OEM_ID_LEN		6
#define SDT_SIGN_LEN		4

#define RSDP_SIGNATURE		"RSD PTR "
#define RSDT_SIGNATURE		"RSDT"
#define HPET_SIGNATURE		"HPET"
#define APIC_SIGNATURE		"APIC"
#define FADT_SIGNATURE		"FACP"
#define DSDT_SIGNATURE		"DSDT"

#define NR_HPET_TIMER_BLOCKS	8

/* Root system description pointer */
struct acpi_rsdp {
	u8 signature[RSDP_SIGN_LEN];
	u8 checksum;
	u8 oem_id[OEM_ID_LEN];
	u8 rev;
	u32 rsdt_addr;
	u32 rsdt_len;
	u64 xsdt_addr;
	u8 xchecksum;
	u8 reserved[3];
} __packed;

struct acpi_sdt_hdr {
	u8 signature[SDT_SIGN_LEN];
	u32 len;
	u8 rev;
	u8 checksum;
	u8 oem_id[OEM_ID_LEN];
	u64 oem_table_id;
	u32 oem_rev;
	u32 creator_id;
	u32 creator_rev;
} __packed;


#define MAX_RSDT	35 /* ACPI defines 35 signatures */

struct acpi_rsdt {
	struct acpi_sdt_hdr hdr;
	u32 data[MAX_RSDT];
};

struct acpi_madt_hdr {
	struct acpi_sdt_hdr	hdr;
	u32			local_apic_address;
	u32		flags;
};

#define ACPI_MADT_TYPE_LAPIC		0
#define ACPI_MADT_TYPE_IOAPIC		1
#define ACPI_MADT_TYPE_INT_SRC		2
#define ACPI_MADT_TYPE_NMI_SRC		3
#define ACPI_MADT_TYPE_LAPIC_NMI	4
#define ACPI_MADT_TYPE_LAPIC_ADRESS	5
#define ACPI_MADT_TYPE_IOSAPIC		6
#define ACPI_MADT_TYPE_LSAPIC		7
#define ACPI_MADT_TYPE_PLATFORM_INT_SRC	8
#define ACPI_MADT_TYPE_Lx2APIC		9
#define ACPI_MADT_TYPE_Lx2APIC_NMI	10

struct acpi_madt_item_hdr {
	u8	type;
	u8	length;
} __packed;

struct acpi_madt_lapic {
	struct acpi_madt_item_hdr hdr;
	u8	acpi_cpu_id;
	u8	apic_id;
	u32	flags;
} __packed;

struct acpi_madt_ioapic {
	struct acpi_madt_item_hdr hdr;
	u8	id;
	u8	__reserved;
	u32	address;
	u32	global_int_base;
} __packed;

struct acpi_madt_int_src {
	struct acpi_madt_item_hdr hdr;
	u8	bus;
	u8	bus_int;
	u32	global_int;
	u16	mps_flags;
} __packed;

struct acpi_madt_nmi {
	struct acpi_madt_item_hdr hdr;
	u16	flags;
	u32	global_int;
} __packed;

struct acpi_timer_blocks {
	u32 blkid;
	u8 asid;
	u8 rbw;
	u8 rbo;
	u8 resvd;
	u64 base;
	u8 id;
	u16 min_clk_tick;
	u8 pg_prot;
} __packed;

struct acpi_hpet {
	struct acpi_sdt_hdr hdr;
	struct acpi_timer_blocks tmr_blks[NR_HPET_TIMER_BLOCKS];
} __packed;

/* Generic address structure (ACPI 6.x, 5.2.3.2) */
#define ACPI_GAS_SPACE_SYSTEM_IO	1

struct acpi_gas {
	u8	space_id;
	u8	bit_width;
	u8	bit_offset;
	u8	access_size;
	u64	address;
} __packed;

/*
 * Fixed ACPI Description Table (FADT, signature "FACP"). Only the part
 * needed to find the PM1 control registers and the DSDT is described;
 * the offsets in the comments are from the start of the table. Fields
 * past the 32-bit ones (x_*) only exist if the table is long enough.
 */
struct acpi_fadt {
	struct acpi_sdt_hdr hdr;
	u32	firmware_ctrl;		/* 36 */
	u32	dsdt;			/* 40 */
	u8	reserved0;		/* 44 */
	u8	pm_profile;		/* 45 */
	u16	sci_int;		/* 46 */
	u32	smi_cmd;		/* 48 */
	u8	acpi_enable;		/* 52 */
	u8	acpi_disable;		/* 53 */
	u8	s4bios_req;		/* 54 */
	u8	pstate_cnt;		/* 55 */
	u32	pm1a_evt_blk;		/* 56 */
	u32	pm1b_evt_blk;		/* 60 */
	u32	pm1a_cnt_blk;		/* 64 */
	u32	pm1b_cnt_blk;		/* 68 */
	u8	unused[60];		/* 72: up to the 64-bit fields */
	u64	x_firmware_ctrl;	/* 132 */
	u64	x_dsdt;			/* 140 */
	struct acpi_gas x_pm1a_evt_blk;	/* 148 */
	struct acpi_gas x_pm1b_evt_blk;	/* 160 */
	struct acpi_gas x_pm1a_cnt_blk;	/* 172 */
	struct acpi_gas x_pm1b_cnt_blk;	/* 184 */
} __packed;

/* PM1 control register bits */
#define ACPI_PM1_CNT_SCI_EN		(1 << 0)
#define ACPI_PM1_CNT_SLP_TYP_SHIFT	10
#define ACPI_PM1_CNT_SLP_TYP_MASK	(0x7 << ACPI_PM1_CNT_SLP_TYP_SHIFT)
#define ACPI_PM1_CNT_SLP_EN		(1 << 13)

int acpi_init(void);

/*
 * Put the machine in the S5 (soft off) state. Only returns, with an
 * error, if the ACPI tables didn't describe how to do it or if the
 * machine is still running afterwards.
 */
int acpi_poweroff(void);

#endif /* __ACPI_H__ */
