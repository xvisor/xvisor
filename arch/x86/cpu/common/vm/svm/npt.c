/**
 * Copyright (c) 2026 Himanshu Chauhan.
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
 * @file npt.c
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
 * @brief AMD nested page tables (NPT).
 *
 * The nested page table translates guest physical to host physical
 * addresses. It has the format of ordinary 4-level long mode page
 * tables, rooted at the VMCB nCR3. All nested walks count as user
 * accesses, so the U/S bit has to be set at every level.
 *
 * Like EPT on Intel, the table starts empty and guest RAM is mapped
 * lazily from the nested page fault handler. Emulated device memory is
 * never mapped so that every access to it faults and gets emulated.
 */
#include <vmm_error.h>
#include <vmm_types.h>
#include <vmm_stdio.h>
#include <vmm_host_aspace.h>
#include <libs/stringlib.h>
#include <cpu_vm.h>
#include <arch_guest_helper.h>
#include <vm/svm.h>
#include <x86_debug_log.h>

DEFINE_X86_DEBUG_LOG_SUBSYS_LEVEL(npt, X86_DEBUG_LOG_LVL_INFO);

#define NPT_PRESENT		(1ULL << 0)
#define NPT_WRITE		(1ULL << 1)
#define NPT_USER		(1ULL << 2)
#define NPT_LARGE		(1ULL << 7)	/* 2MB/1GB leaf */
#define NPT_ADDR_MASK		0x000ffffffffff000ULL

/* Rights of every entry we create: guest RAM is read/write/execute */
#define NPT_TABLE_PROT		(NPT_PRESENT | NPT_WRITE | NPT_USER)
#define NPT_LEAF_PROT		(NPT_PRESENT | NPT_WRITE | NPT_USER)

static inline u32 npt_index(physical_addr_t gpa, int level)
{
	/* level 4: PML4, 3: PDPT, 2: PD, 1: PT */
	return (gpa >> (12 + 9 * (level - 1))) & 0x1ff;
}

/*
 * Return the next level table that @entry points to, creating it when
 * the entry is empty. Fails if the entry maps a large page.
 */
static u64 *npt_next_table(struct vcpu_hw_context *context, u64 *entry)
{
	physical_addr_t phys;
	virtual_addr_t virt;

	if (*entry & NPT_PRESENT) {
		if (*entry & NPT_LARGE)
			return NULL;
		if (vmm_host_pa2va(*entry & NPT_ADDR_MASK, &virt) != VMM_OK)
			return NULL;
		return (u64 *)virt;
	}

	virt = get_free_page_for_pagemap(context, &phys);
	if (!virt) {
		X86_DEBUG_LOG(npt, LVL_ERR,
			      "Out of nested page table memory\n");
		return NULL;
	}
	memset((void *)virt, 0, VMM_PAGE_SIZE);

	*entry = (phys & NPT_ADDR_MASK) | NPT_TABLE_PROT;

	return (u64 *)virt;
}

/**
 * npt_create_map - map guest physical page(s) to host physical memory
 * @context: vCPU context
 * @gpa:     guest physical address, aligned to @size
 * @hpa:     host physical address, aligned to @size
 * @size:    VMM_PAGE_SIZE or SZ_2M
 *
 * Returns VMM_OK when mapped (or already mapped the same way) and
 * VMM_EBUSY when something else lives there, e.g. a 2MB mapping is
 * asked for where 4K pages already exist. The caller then falls back
 * to 4K pages.
 */
int npt_create_map(struct vcpu_hw_context *context, physical_addr_t gpa,
		   physical_addr_t hpa, physical_size_t size)
{
	u64 *table = (u64 *)context->n_cr3;
	int leaf_level = (size == SZ_2M) ? 2 : 1;
	u64 *entry, val;
	int level;

	for (level = 4; level > leaf_level; level--) {
		table = npt_next_table(context,
				       &table[npt_index(gpa, level)]);
		if (!table)
			return VMM_EBUSY;
	}

	entry = &table[npt_index(gpa, leaf_level)];
	val = (hpa & NPT_ADDR_MASK) | NPT_LEAF_PROT;
	if (leaf_level == 2)
		val |= NPT_LARGE;

	if (*entry & NPT_PRESENT) {
		/* A page table hangs off this PDE, or a different page */
		if ((*entry & ~(u64)0x60) != val)	/* ignore A/D bits */
			return VMM_EBUSY;
		return VMM_OK;
	}

	*entry = val;

	/*
	 * The entry was not present before, which the processor doesn't
	 * cache, but flush the guest TLB anyway on the next VMRUN to be
	 * on the safe side. This only happens while the guest touches
	 * its memory for the first time.
	 */
	context->vmcb->tlb_control = 1;

	return VMM_OK;
}

/* Allocate the (empty) top level table. Returns its physical address. */
int npt_init(struct vcpu_hw_context *context, physical_addr_t *ncr3)
{
	physical_addr_t phys;
	virtual_addr_t pml4 = get_free_page_for_pagemap(context, &phys);

	if (!pml4) {
		X86_DEBUG_LOG(npt, LVL_ERR, "Failed to allocate NPT root\n");
		return VMM_ENOMEM;
	}

	memset((void *)pml4, 0, VMM_PAGE_SIZE);
	context->n_cr3 = pml4;
	*ncr3 = phys;

	return VMM_OK;
}
