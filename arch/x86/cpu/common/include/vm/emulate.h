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
 * @file emulate.h
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
 * @brief Vendor neutral guest instruction and device access emulation.
 *
 * Intel VMX and AMD SVM keep the guest state in different places (the
 * VMCS is accessed with VMREAD/VMWRITE, the VMCB is plain memory). The
 * code in here only needs a handful of guest registers, which the
 * backend provides through the guest state callbacks of the vCPU
 * hardware context (see struct x86_guest_state).
 */
#ifndef __VM_EMULATE_H__
#define __VM_EMULATE_H__

#include <vmm_types.h>
#include <cpu_features.h>
#include <cpu_vm.h>

/* XSAVE state components */
#define XSTATE_X87		(1ULL << 0)
#define XSTATE_SSE		(1ULL << 1)
#define XSTATE_AVX		(1ULL << 2)

/*
 * XSAVE state components offered to guests (subset of x87 | SSE | AVX
 * supported by the host). Zero when the host has no XSAVE.
 */
extern u64 x86_guest_xcr0_mask;

/* Enable XSAVE on this CPU and work out x86_guest_xcr0_mask */
extern void x86_guest_xsave_init(void);

/* Load the guest XCR0 before entering the guest */
static inline void x86_guest_load_xcr0(struct vcpu_hw_context *context)
{
	if (x86_guest_xcr0_mask && xgetbv(0) != context->g_xcr0)
		xsetbv(0, context->g_xcr0);
}

/*
 * Validate a guest XSETBV. Returns VMM_OK if the value was accepted
 * (and loaded), VMM_ENOTSUPP if XSAVE isn't offered (#UD), or
 * VMM_EINVALID for a bad index/value (#GP).
 */
extern int x86_guest_xsetbv(struct vcpu_hw_context *context, u32 index,
			    u64 val);

/*
 * Compute what the guest sees for CPUID(@leaf, @subleaf). @cr4 is the
 * guest's own CR4 (OSXSAVE is mirrored from it).
 */
extern void x86_guest_cpuid(u32 leaf, u32 subleaf, u64 cr4,
			    u32 *a, u32 *b, u32 *c, u32 *d);

/* Read/write a guest general purpose register (RSP is in the VMCS/VMCB) */
extern u64 x86_get_gpr(struct vcpu_hw_context *context, int reg);
extern void x86_set_gpr(struct vcpu_hw_context *context, int reg, u64 val);

/* Is the guest currently executing 64-bit code? */
extern bool x86_guest_in_long_mode(struct vcpu_hw_context *context);

/* Translate a guest linear address using the guest's own page tables */
extern int x86_gva_to_gpa(struct vcpu_hw_context *context, u64 gva,
			  physical_addr_t *gpa);

/* Copy to/from guest linear address space (may cross pages) */
extern int x86_read_guest_linear(struct vcpu_hw_context *context, u64 gva,
				 void *buf, u32 len);
extern int x86_write_guest_linear(struct vcpu_hw_context *context, u64 gva,
				  const void *buf, u32 len);

/*
 * Emulate the instruction at guest RIP that accessed MMIO at @gpa.
 * Retires the instruction on success.
 */
extern int x86_emulate_mmio(struct vcpu_hw_context *context,
			    physical_addr_t gpa);

/*
 * Port I/O on the emulated ISA bus. Ports with no device behave like
 * an empty bus: reads return all ones, writes are dropped.
 */
extern u32 x86_guest_port_read(struct vcpu_hw_context *context, u32 port,
			       u32 size);
extern void x86_guest_port_write(struct vcpu_hw_context *context, u32 port,
				 u32 size, u32 val);

/*
 * String I/O (INS/OUTS, optionally REP prefixed) starting at guest
 * linear address @lin. @addr_mask is the address size mask (0xffff,
 * 0xffffffff or ~0). Updates RCX and RSI/RDI. Returns VMM_EFAIL if
 * the memory operand isn't reachable; the caller injects the fault.
 * The caller retires the instruction on success.
 */
extern int x86_guest_string_io(struct vcpu_hw_context *context, u32 port,
			       u32 size, bool in, bool rep, u64 lin,
			       u64 addr_mask);

#endif /* __VM_EMULATE_H__ */
