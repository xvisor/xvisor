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
 * @file vmx_emulate.h
 * @author Himanshu Chauhan (hschauhan@nulltrace.org)
 * @brief Guest memory access and instruction emulation helpers for VMX.
 */
#ifndef __VMX_EMULATE_H__
#define __VMX_EMULATE_H__

#include <vmm_types.h>
#include <cpu_vm.h>

/* Read/write a guest general purpose register (RSP lives in the VMCS) */
extern u64 vmx_get_gpr(struct vcpu_hw_context *context, int reg);
extern void vmx_set_gpr(struct vcpu_hw_context *context, int reg, u64 val);

/* Translate a guest linear address using the guest's own page tables */
extern int vmx_gva_to_gpa(struct vcpu_hw_context *context, u64 gva,
			  physical_addr_t *gpa);

/* Copy to/from guest linear address space (may cross pages) */
extern int vmx_read_guest_linear(struct vcpu_hw_context *context, u64 gva,
				 void *buf, u32 len);
extern int vmx_write_guest_linear(struct vcpu_hw_context *context, u64 gva,
				  const void *buf, u32 len);

/* Emulate the instruction at guest RIP that accessed MMIO at @gpa */
extern int vmx_emulate_mmio(struct vcpu_hw_context *context,
			    physical_addr_t gpa);

/* Is the guest currently executing 64-bit code? */
extern bool vmx_guest_in_long_mode(struct vcpu_hw_context *context);

#endif /* __VMX_EMULATE_H__ */
