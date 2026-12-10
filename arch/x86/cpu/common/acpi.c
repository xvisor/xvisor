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
 * @file acpi.c
 * @author Himanshu Chauhan (hschauhan@nulltrace.org)
 * @brief ACPI parser.
 * Some part of the code for MADT and other SDT parsing
 * is taken, with some modifications, from MINIX3.
 *
 * My sincere thanks for MINIX3 developers.
 */

#include <vmm_types.h>
#include <vmm_host_aspace.h>
#include <vmm_stdio.h>
#include <vmm_error.h>
#include <vmm_heap.h>
#include <vmm_devtree.h>
#include <vmm_host_io.h>
#include <vmm_macros.h>
#include <libs/stringlib.h>
#include <arch_barrier.h>
#include <arch_cpu.h>
#include <cpu_mmu.h>
#include <cpu_apic.h>
#include <cpu_features.h>
#include <acpi.h>

/*
 * What is needed to put the machine into S5 (soft off), collected from
 * the FADT and the DSDT at boot and used by acpi_poweroff() later.
 */
static struct acpi_pm_info {
	bool	valid;		/* S5 values found in the DSDT */
	u16	pm1a_cnt;	/* PM1a control port (mandatory) */
	u16	pm1b_cnt;	/* PM1b control port, 0 if absent */
	u16	smi_cmd;	/* port to switch to ACPI mode, 0 if n/a */
	u8	acpi_enable;	/* value to write to smi_cmd for that */
	u8	s5_typa;	/* SLP_TYPa for S5 */
	u8	s5_typb;	/* SLP_TYPb for S5 */
	physical_addr_t dsdt_pa; /* DSDT, parsed after the other tables */
} acpi_pm;

/* AML opcodes needed to find the \_S5 package in the DSDT */
#define AML_ZERO_OP		0x00
#define AML_ONE_OP		0x01
#define AML_NAME_OP		0x08
#define AML_BYTE_PREFIX		0x0a
#define AML_WORD_PREFIX		0x0b
#define AML_PACKAGE_OP		0x12
#define AML_ROOT_CHAR		'\\'

struct acpi_search_area acpi_areas[] = {
	{ "Extended BIOS Data Area (EBDA)", 0x0009FC00, 0x0009FFFF },
	{ "BIOS Read-Only Memory", 0xE0000, 0xFFFFF },
	{ NULL, 0, 0 },
};

static u64 __init locate_rsdp_in_area(virtual_addr_t vaddr, u32 size)
{
	virtual_addr_t addr;

	for (addr = vaddr; addr < (vaddr + size); addr += 16) {
		if (!memcmp((const void *)addr, RSDP_SIGNATURE,
				RSDP_SIGN_LEN)) {
			return addr;
		}
	}

	return 0;
}

static int __init acpi_check_csum(struct acpi_sdt_hdr * tb, size_t size)
{
	u8 total = 0;
	int i;
	for (i = 0; i < size; i++)
		total += ((unsigned char *)tb)[i];

	return total == 0 ? 0 : -1;
}

static int __init acpi_check_signature(const char *orig, const char *match)
{
	return strncmp(orig, match, SDT_SIGN_LEN);
}

static int __init acpi_read_sdt_at(void *sdt_va,
					struct acpi_sdt_hdr * tb,
					size_t size,
					const char * name)
{
	struct acpi_sdt_hdr hdr;

	/* if NULL is supplied, we only return the size of the table */
	if (tb == NULL) {
		memcpy(&hdr, sdt_va, sizeof(struct acpi_sdt_hdr));
		return hdr.len;
	}

	memcpy(tb, sdt_va, sizeof(struct acpi_sdt_hdr));

	if (acpi_check_signature((const char *)tb->signature,
				 (const char *)name)) {
		vmm_printf("ACPI ERROR: acpi %s signature does not match\n", name);
		return VMM_EFAIL;
	}

	if (size < tb->len) {
		vmm_printf("ACPI ERROR: acpi buffer too small for %s\n", name);
		return VMM_EFAIL;
	}

	memcpy(tb, sdt_va, tb->len);

	if (acpi_check_csum(tb, tb->len)) {
		vmm_printf("ACPI ERROR: acpi %s checksum does not match\n", name);
		return VMM_EFAIL;
	}

	return tb->len;
}

static void * __init acpi_madt_get_typed_item(struct acpi_madt_hdr * hdr,
						unsigned char type,
						unsigned idx)
{
	u8 * t, * end;
	int i;

	t = (u8 *) hdr + sizeof(struct acpi_madt_hdr);
	end = (u8 *) hdr + hdr->hdr.len;

	i = 0;
	while(t < end) {
		if (type == ((struct acpi_madt_item_hdr *) t)->type) {
			if (i == idx)
				return t;
			else
				i++;
		}
		t += ((struct acpi_madt_item_hdr *) t)->length;
	}

	return NULL;
}

static virtual_addr_t __init find_root_system_descriptor(void)
{
	struct acpi_search_area *carea = &acpi_areas[0];
	virtual_addr_t area_map;
	virtual_addr_t rsdp_base = 0;
	virtual_size_t sz = 0;

	while (carea->area_name) {
		vmm_printf("Search for RSDP in %s... ", carea->area_name);

		sz = carea->phys_end - carea->phys_start;

		area_map = vmm_host_memmap(carea->phys_start, sz,
					   VMM_MEMORY_FLAGS_NORMAL_NOCACHE);

		BUG_ON((void *)area_map == NULL);

		if ((rsdp_base
		     = locate_rsdp_in_area(area_map, sz)) != 0) {
			vmm_printf("found.\n");
			break;
		}

		rsdp_base = 0;
		carea++;
		vmm_host_memunmap(area_map);
		vmm_printf("not found.\n");
	}

	if (likely(rsdp_base))
		vmm_printf("RSDP Base: 0x%"PRIADDR"\n", rsdp_base);

	return rsdp_base;
}

static int __init acpi_populate_ioapic_devtree(struct acpi_madt_hdr *madt_hdr,
					struct vmm_devtree_node *cnode)
{
	unsigned int idx = 0;
	int ret = VMM_OK;
	struct acpi_madt_ioapic *ioapic;
	char ioapic_nm[256];

	for (;;) {
		ioapic = (struct acpi_madt_ioapic *)
			acpi_madt_get_typed_item(madt_hdr, ACPI_MADT_TYPE_IOAPIC,
						idx);
		if (!ioapic)
			break;

		memset(ioapic_nm, 0, sizeof(ioapic_nm));
		vmm_sprintf(ioapic_nm, VMM_DEVTREE_IOAPIC_NODE_FMT, idx);
		struct vmm_devtree_node *nnode = vmm_devtree_addnode(cnode, ioapic_nm);

		if (vmm_devtree_setattr(nnode, VMM_DEVTREE_IOAPIC_PADDR_ATTR_NAME,
						&ioapic->address, VMM_DEVTREE_ATTRTYPE_PHYSADDR,
						sizeof(physical_addr_t), FALSE) != VMM_OK) {
			ret = VMM_EFAIL;
			break;
		}

		if (vmm_devtree_setattr(nnode, VMM_DEVTREE_IOAPIC_GINT_BASE_ATTR_NAME,
						&ioapic->global_int_base, VMM_DEVTREE_ATTRTYPE_UINT32,
						sizeof(ioapic->global_int_base), FALSE) != VMM_OK) {
			ret = VMM_EFAIL;
			break;
		}

		idx++;
	}

	vmm_devtree_setattr(cnode, VMM_DEVTREE_NR_IOAPIC_ATTR_NAME,
			&idx, VMM_DEVTREE_ATTRTYPE_UINT32, sizeof(idx), FALSE);

	return ret;
}

static int __init acpi_populate_lapic_devtree(struct acpi_madt_hdr *madt_hdr,
						struct vmm_devtree_node *cnode)
{
	unsigned int idx = 0;
	int ret = VMM_OK;
	struct acpi_madt_lapic *lapic;
	char lapic_nm[256];

	for (;;) {
		lapic = (struct acpi_madt_lapic *)
			acpi_madt_get_typed_item(madt_hdr, ACPI_MADT_TYPE_LAPIC,
						idx);
		if (!lapic)
			break;

		memset(lapic_nm, 0, sizeof(lapic_nm));
		vmm_sprintf(lapic_nm, VMM_DEVTREE_LAPIC_PCPU_NODE_FMT, idx);
		struct vmm_devtree_node *nnode = vmm_devtree_addnode(cnode, lapic_nm);

		if (vmm_devtree_setattr(nnode, VMM_DEVTREE_LAPIC_CPU_ID_ATTR_NAME,
						&lapic->acpi_cpu_id, VMM_DEVTREE_ATTRTYPE_UINT32,
						sizeof(lapic->acpi_cpu_id), FALSE) != VMM_OK) {
			ret = VMM_EFAIL;
			break;
		}

		if (vmm_devtree_setattr(nnode, VMM_DEVTREE_LAPIC_LAPIC_ID_ATTR_NAME,
						&lapic->apic_id, VMM_DEVTREE_ATTRTYPE_UINT32,
						sizeof(lapic->apic_id), FALSE) != VMM_OK) {
			ret = VMM_EFAIL;
			break;
		}

		idx++;
	}

	vmm_devtree_setattr(cnode, VMM_DEVTREE_NR_LAPIC_ATTR_NAME,
			&idx, VMM_DEVTREE_ATTRTYPE_UINT32, sizeof(idx), FALSE);

	return ret;
}

/*
 * Read one integer element of an AML package. Only the encodings
 * firmware uses for sleep type values are understood.
 * Returns the number of bytes consumed, 0 on failure.
 */
static u32 __init acpi_aml_read_int(const u8 *p, const u8 *end, u8 *val)
{
	if (p >= end)
		return 0;

	switch (p[0]) {
	case AML_ZERO_OP:
		*val = 0;
		return 1;
	case AML_ONE_OP:
		*val = 1;
		return 1;
	case AML_BYTE_PREFIX:
		if (p + 1 >= end)
			return 0;
		*val = p[1];
		return 2;
	case AML_WORD_PREFIX:
		if (p + 2 >= end)
			return 0;
		*val = p[1];	/* sleep types are 3 bits wide */
		return 3;
	default:
		return 0;
	}
}

/*
 * Find the sleep type values for S5 in the DSDT. Interpreting AML is far
 * more than we need: firmware declares the values as a plain package,
 *
 *	Name (\_S5, Package () { SLP_TYPa, SLP_TYPb, ... })
 *
 * which is encoded as NameOp ['\'] "_S5_" PackageOp PkgLength
 * NumElements followed by the elements. Look for exactly that.
 */
static int __init acpi_find_s5(const u8 *aml, u32 len, u8 *typa, u8 *typb)
{
	const u8 *end = aml + len;
	const u8 *p;
	u32 i, n;

	for (i = 0; i + 4 < len; i++) {
		if (memcmp(aml + i, "_S5_", 4))
			continue;

		/* Must be the name being declared, not a reference to it */
		if (!((i >= 1 && aml[i - 1] == AML_NAME_OP) ||
		      (i >= 2 && aml[i - 2] == AML_NAME_OP &&
		       aml[i - 1] == AML_ROOT_CHAR)))
			continue;

		p = aml + i + 4;
		if (p >= end || *p++ != AML_PACKAGE_OP)
			continue;

		/* PkgLength: bits 7:6 of the lead byte count extra bytes */
		if (p >= end)
			continue;
		p += ((*p >> 6) & 0x3) + 1;

		/* NumElements */
		if (p >= end || *p++ < 2)
			continue;

		n = acpi_aml_read_int(p, end, typa);
		if (!n)
			continue;
		if (!acpi_aml_read_int(p + n, end, typb))
			continue;

		return VMM_OK;
	}

	return VMM_ENOENT;
}

/* Port of a PM1 control block, from the 32-bit field or the GAS one */
static u16 __init acpi_pm1_cnt_port(struct acpi_fadt *fadt, u32 blk,
				    u32 gas_end, struct acpi_gas *gas)
{
	if (blk)
		return (u16)blk;

	if (fadt->hdr.len >= gas_end &&
	    gas->space_id == ACPI_GAS_SPACE_SYSTEM_IO)
		return (u16)gas->address;

	return 0;
}

/*
 * Collect what acpi_poweroff() needs from the FADT: the PM1 control
 * ports, how to switch to ACPI mode and where the DSDT is.
 */
static int __init acpi_parse_fadt(struct acpi_fadt *fadt)
{
	physical_addr_t dsdt_pa;

	acpi_pm.pm1a_cnt = acpi_pm1_cnt_port(fadt, fadt->pm1a_cnt_blk,
				offsetof(struct acpi_fadt, x_pm1b_cnt_blk),
				&fadt->x_pm1a_cnt_blk);
	acpi_pm.pm1b_cnt = acpi_pm1_cnt_port(fadt, fadt->pm1b_cnt_blk,
				sizeof(struct acpi_fadt),
				&fadt->x_pm1b_cnt_blk);
	acpi_pm.smi_cmd = (u16)fadt->smi_cmd;
	acpi_pm.acpi_enable = fadt->acpi_enable;

	if (!acpi_pm.pm1a_cnt) {
		vmm_printf("ACPI: no PM1a control port, power off not "
			   "supported\n");
		return VMM_ENOTAVAIL;
	}

	dsdt_pa = fadt->dsdt;
	if (fadt->hdr.len >= offsetof(struct acpi_fadt, x_pm1a_evt_blk) &&
	    fadt->x_dsdt)
		dsdt_pa = fadt->x_dsdt;
	acpi_pm.dsdt_pa = dsdt_pa;

	return dsdt_pa ? VMM_OK : VMM_ENOTAVAIL;
}

/*
 * Find the S5 sleep type values in the DSDT. Called once the other
 * tables are unmapped: the host can't map a physical range that
 * partially overlaps an existing mapping, and firmware usually puts
 * the DSDT right next to the FADT.
 */
static int __init acpi_parse_dsdt(physical_addr_t dsdt_pa)
{
	struct acpi_sdt_hdr *dsdt;
	u32 dsdt_len;
	int rc;

	/* Map the header to learn the size, then the whole table */
	dsdt = (struct acpi_sdt_hdr *)vmm_host_iomap(dsdt_pa,
						     sizeof(*dsdt));
	if (!dsdt)
		return VMM_ENOMEM;
	dsdt_len = dsdt->len;
	rc = acpi_check_signature((const char *)dsdt->signature,
				  DSDT_SIGNATURE);
	vmm_host_iounmap((virtual_addr_t)dsdt);
	if (rc || dsdt_len < sizeof(*dsdt)) {
		vmm_printf("ACPI ERROR: bad DSDT at 0x%"PRIPADDR"\n", dsdt_pa);
		return VMM_EFAIL;
	}

	dsdt = (struct acpi_sdt_hdr *)vmm_host_iomap(dsdt_pa, dsdt_len);
	if (!dsdt)
		return VMM_ENOMEM;
	rc = acpi_find_s5((const u8 *)(dsdt + 1), dsdt_len - sizeof(*dsdt),
			  &acpi_pm.s5_typa, &acpi_pm.s5_typb);
	vmm_host_iounmap((virtual_addr_t)dsdt);

	if (rc) {
		vmm_printf("ACPI: no \\_S5 object in DSDT, power off not "
			   "supported\n");
		return rc;
	}

	acpi_pm.valid = TRUE;
	vmm_printf("ACPI: S5 via PM1a 0x%x PM1b 0x%x SLP_TYP %d/%d\n",
		   acpi_pm.pm1a_cnt, acpi_pm.pm1b_cnt,
		   acpi_pm.s5_typa, acpi_pm.s5_typb);

	return VMM_OK;
}

/* Write a sleep type with SLP_EN to one PM1 control register */
static void acpi_pm1_sleep(u16 port, u8 slp_typ)
{
	u16 val = vmm_inw(port);

	val &= ~(ACPI_PM1_CNT_SLP_TYP_MASK | ACPI_PM1_CNT_SLP_EN);
	val |= (slp_typ << ACPI_PM1_CNT_SLP_TYP_SHIFT) &
		ACPI_PM1_CNT_SLP_TYP_MASK;
	/* Like Linux, set the type first and then the enable bit */
	vmm_outw(val, port);
	vmm_outw(val | ACPI_PM1_CNT_SLP_EN, port);
}

int acpi_poweroff(void)
{
	u32 loops;

	if (!acpi_pm.valid)
		return VMM_ENOTAVAIL;

	/*
	 * Sleep states can only be entered in ACPI mode (SCI_EN set).
	 * Firmware leaves the machine in legacy mode until the OS asks
	 * for ACPI mode through the SMI command port.
	 */
	if (!(vmm_inw(acpi_pm.pm1a_cnt) & ACPI_PM1_CNT_SCI_EN) &&
	    acpi_pm.smi_cmd && acpi_pm.acpi_enable) {
		vmm_outb(acpi_pm.acpi_enable, acpi_pm.smi_cmd);
		for (loops = 0; loops < 1000000; loops++)
			if (vmm_inw(acpi_pm.pm1a_cnt) & ACPI_PM1_CNT_SCI_EN)
				break;
	}

	acpi_pm1_sleep(acpi_pm.pm1a_cnt, acpi_pm.s5_typa);
	if (acpi_pm.pm1b_cnt)
		acpi_pm1_sleep(acpi_pm.pm1b_cnt, acpi_pm.s5_typb);

	/* Give the chipset some time to cut the power */
	for (loops = 0; loops < 100000000; loops++)
		arch_cpu_relax();

	return VMM_EFAIL;
}

static int __init process_acpi_sdt_table(char *tab_sign, void *tab_data)
{
	struct vmm_devtree_node *node = vmm_devtree_getnode(VMM_DEVTREE_PATH_SEPARATOR_STRING
							VMM_DEVTREE_MOTHERBOARD_NODE_NAME);
	/* FIXME: First find if tab_size already exists. */
	struct vmm_devtree_node *cnode = vmm_devtree_addnode(node, tab_sign);

	vmm_devtree_dref_node(node);
	if (!strncmp(tab_sign, APIC_SIGNATURE, strlen(APIC_SIGNATURE))) {
		struct acpi_madt_hdr *madt_hdr;
		madt_hdr = (struct acpi_madt_hdr *)tab_data;
		if (acpi_populate_ioapic_devtree(madt_hdr, cnode) != VMM_OK)
			return VMM_EFAIL;

		if (acpi_populate_lapic_devtree(madt_hdr, cnode) != VMM_OK)
			return VMM_EFAIL;
	} else if (!strncmp(tab_sign, HPET_SIGNATURE, strlen(HPET_SIGNATURE))) {
		struct acpi_hpet hpet_chip, *hpet;
		int nr_hpet_blks, i;
		char hpet_nm[256];

		if (acpi_read_sdt_at(tab_data,
				     (struct acpi_sdt_hdr *)&hpet_chip,
				     sizeof(struct acpi_hpet),
				     HPET_SIGNATURE) < 0) {
			return VMM_EFAIL;
		}

		hpet = (struct acpi_hpet *)tab_data;
		nr_hpet_blks = (hpet->hdr.len - sizeof(struct acpi_sdt_hdr))
			/sizeof(struct acpi_timer_blocks);

		vmm_devtree_setattr(cnode, VMM_DEVTREE_NR_HPET_ATTR_NAME,
				&nr_hpet_blks, VMM_DEVTREE_ATTRTYPE_UINT32,
				sizeof(nr_hpet_blks), FALSE);

		for (i = 0; i < nr_hpet_blks; i++) {
			memset(hpet_nm, 0, sizeof(hpet_nm));
			vmm_sprintf(hpet_nm, VMM_DEVTREE_HPET_NODE_FMT, i);
			struct vmm_devtree_node *nnode = vmm_devtree_addnode(cnode, hpet_nm);

			BUG_ON(nnode == NULL);

			if (vmm_devtree_setattr(nnode, VMM_DEVTREE_HPET_ID_ATTR_NAME,
							&hpet->tmr_blks[i].asid,
							VMM_DEVTREE_ATTRTYPE_UINT32,
							sizeof(hpet->tmr_blks[i].asid), FALSE) != VMM_OK) {
				return VMM_EFAIL;
			}

			if (vmm_devtree_setattr(nnode, VMM_DEVTREE_HPET_PADDR_ATTR_NAME,
							&hpet->tmr_blks[i].base, VMM_DEVTREE_ATTRTYPE_PHYSADDR,
							sizeof(physical_addr_t), FALSE) != VMM_OK) {
				return VMM_EFAIL;
			}
		}
	} else if (!strncmp(tab_sign, FADT_SIGNATURE, strlen(FADT_SIGNATURE))) {
		/* Power off support is optional; don't fail the boot */
		acpi_parse_fadt((struct acpi_fadt *)tab_data);
	}

	return VMM_OK;
}

int __init acpi_init(void)
{
	int i, nr_sys_hdr, ret = VMM_EFAIL;
	struct acpi_rsdp *root_desc = NULL;
	struct acpi_rsdt rsdt, *prsdt;

	vmm_printf("Starting to parse ACPI tables...\n");
	root_desc = (struct acpi_rsdp *)find_root_system_descriptor();

	if (root_desc == NULL) {
		vmm_printf("ACPI ERROR: No root system descriptor"
			" table found!\n");
		goto rdesc_fail;
	}

	if (root_desc->rsdt_addr == 0) {
		vmm_printf("ACPI ERROR: No root descriptor found"
			" in RSD Pointer!\n");
		goto rsdt_fail;
	}

	prsdt = (struct acpi_rsdt *)vmm_host_iomap(root_desc->rsdt_addr, PAGE_SIZE);
	if (unlikely(!prsdt)) {
		vmm_printf("ACPI ERROR: Failed to map physical address 0x%x.\n",
			   root_desc->rsdt_addr);
		goto rsdt_fail;
	}

	if (acpi_read_sdt_at(prsdt, (struct acpi_sdt_hdr *)&rsdt,
				sizeof(struct acpi_rsdt), RSDT_SIGNATURE) < 0) {
		goto sdt_fail;
	}

	nr_sys_hdr = (rsdt.hdr.len - sizeof(struct acpi_sdt_hdr))/sizeof(u32);

	for (i = 0; i < nr_sys_hdr; i++) {
		struct acpi_sdt_hdr *hdr;
		char sign[32];

		memset(sign, 0, sizeof(sign));
		hdr = (struct acpi_sdt_hdr *) vmm_host_iomap(rsdt.data[i], PAGE_SIZE);

		if (hdr == NULL) {
			vmm_printf("ACPI ERROR: Cannot read header at 0x%x\n",
				rsdt.data[i]);
			goto sdt_fail;
		}

		memcpy(sign, hdr->signature, SDT_SIGN_LEN);
		sign[SDT_SIGN_LEN] = 0;

		if (process_acpi_sdt_table((char *)sign, (void *)hdr) != VMM_OK) {
			vmm_host_iounmap((virtual_addr_t)hdr);
			goto sdt_fail;
		}

		vmm_host_iounmap((virtual_addr_t)hdr);
	}

	ret = VMM_OK;

 sdt_fail:
	vmm_host_iounmap((virtual_addr_t)prsdt);

 rsdt_fail:

	vmm_host_iounmap((virtual_addr_t)root_desc);

	/* Everything else is unmapped now, see acpi_parse_dsdt() */
	if (acpi_pm.dsdt_pa)
		acpi_parse_dsdt(acpi_pm.dsdt_pa);
 rdesc_fail:

	return ret;
}

