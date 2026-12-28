/**
 * Copyright (c) 2013 Himanshu Chauhan.
 * All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.	 See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 * @file amd_svm.h
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
 * @brief Header file for SVM's definition.
 */

#ifndef _AMD_SVM_H__
#define _AMD_SVM_H__

#include <vmm_types.h>
#include <cpu_features.h>
#include <cpu_vm.h>
#include <vm/vmcb.h>

#ifndef __ASSEMBLY__

static inline void clgi(void)
{
	asm volatile("clgi\n\t");
}

static inline void stgi(void)
{
	asm volatile("stgi\n\t");
}

extern int amd_setup_vm_control(struct vcpu_hw_context *context);
extern int amd_init(struct cpuinfo_x86 *cpuinfo);

/* Processor saves the next RIP in the VMCB on instruction intercepts */
extern bool svm_has_nrips;

/* Put the vCPU in its RESET state */
extern void svm_set_vm_to_powerup_state(struct vcpu_hw_context *context);

/* Nested page table (npt.c) */
extern int npt_init(struct vcpu_hw_context *context, physical_addr_t *ncr3);
extern int npt_create_map(struct vcpu_hw_context *context,
			  physical_addr_t gpa, physical_addr_t hpa,
			  physical_size_t size);

#endif

#endif /* _AMD_SVM_H__ */
