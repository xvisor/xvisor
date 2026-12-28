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
 * @file guest_cpu.c
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
 * @brief Guest CPU identification (CPUID) and XSAVE state control.
 *
 * Shared by Intel VMX and AMD SVM: both intercept CPUID and XSETBV and
 * call in here to work out what the guest may see and use.
 */
#include <vmm_error.h>
#include <vmm_types.h>
#include <processor_flags.h>
#include <cpu_features.h>
#include <control_reg_access.h>
#include <cpu_vm.h>
#include <vm/emulate.h>

/*
 * ---------------------------------------------------------------------
 * XSAVE
 * ---------------------------------------------------------------------
 */
u64 x86_guest_xcr0_mask;

/*
 * Turn on XSAVE in the host (CR4.OSXSAVE) so that XCR0 can be switched
 * to the guest's value. The hypervisor itself is built without FPU/SIMD
 * code and never uses the extended state, so it does not care what
 * XCR0 holds while it runs.
 */
void x86_guest_xsave_init(void)
{
	u32 a, b, c, d;

	cpuid_count(1, 0, &a, &b, &c, &d);
	if (!(c & (1U << 26)))	/* CPUID.1:ECX.XSAVE */
		return;

	write_cr4(read_cr4() | X86_CR4_OSXSAVE);

	/* Supported state components; only offer the ones we know */
	cpuid_count(0xd, 0, &a, &b, &c, &d);
	x86_guest_xcr0_mask = a & (XSTATE_X87 | XSTATE_SSE | XSTATE_AVX);
}

/*
 * XSETBV: set an extended control register. Only XCR0 exists. The
 * hardware already checked CPL and CR4.OSXSAVE (those faults have
 * priority over the intercept); we check the value as the architecture
 * requires and keep it as the vCPU's XCR0, loaded before every entry.
 */
int x86_guest_xsetbv(struct vcpu_hw_context *context, u32 index, u64 val)
{
	if (!x86_guest_xcr0_mask)
		return VMM_ENOTSUPP;

	/*
	 * x87 state can't be disabled, AVX needs SSE, and only offered
	 * components may be enabled.
	 */
	if (index != 0 || !(val & XSTATE_X87) ||
	    (val & ~x86_guest_xcr0_mask) ||
	    ((val & XSTATE_AVX) && !(val & XSTATE_SSE)))
		return VMM_EINVALID;

	context->g_xcr0 = val;
	xsetbv(0, val);

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * CPUID
 * ---------------------------------------------------------------------
 *
 * The guest sees the host CPU (same vendor, family, model, caches and
 * instruction set) minus everything we don't virtualize. Feature bits
 * are filtered with whitelists so that new host features never leak to
 * the guest by accident.
 */

/* CPUID.1:ECX */
#define CPUID1_ECX_SSE3		(1U << 0)
#define CPUID1_ECX_PCLMUL	(1U << 1)
#define CPUID1_ECX_SSSE3	(1U << 9)
#define CPUID1_ECX_CX16		(1U << 13)
#define CPUID1_ECX_SSE41	(1U << 19)
#define CPUID1_ECX_SSE42	(1U << 20)
#define CPUID1_ECX_MOVBE	(1U << 22)
#define CPUID1_ECX_POPCNT	(1U << 23)
#define CPUID1_ECX_AES		(1U << 25)
#define CPUID1_ECX_RDRAND	(1U << 30)
#define CPUID1_ECX_HYPERVISOR	(1U << 31)
/* Offered only when the host supports XSAVE (x86_guest_xcr0_mask) */
#define CPUID1_ECX_FMA		(1U << 12)
#define CPUID1_ECX_XSAVE	(1U << 26)
#define CPUID1_ECX_OSXSAVE	(1U << 27)
#define CPUID1_ECX_AVX		(1U << 28)
#define CPUID1_ECX_F16C		(1U << 29)
#define CPUID1_ECX_XSAVE_SET	(CPUID1_ECX_FMA | CPUID1_ECX_XSAVE	\
				 | CPUID1_ECX_AVX | CPUID1_ECX_F16C)
#define CPUID7_EBX_AVX2		(1U << 5)

#define CPUID1_ECX_ALLOWED	(CPUID1_ECX_SSE3 | CPUID1_ECX_PCLMUL	\
				 | CPUID1_ECX_SSSE3 | CPUID1_ECX_CX16	\
				 | CPUID1_ECX_SSE41 | CPUID1_ECX_SSE42	\
				 | CPUID1_ECX_MOVBE | CPUID1_ECX_POPCNT	\
				 | CPUID1_ECX_AES | CPUID1_ECX_RDRAND)

/*
 * CPUID.1:EDX: FPU, VME, DE, PSE, TSC, MSR, PAE, CX8, SEP, PGE, CMOV,
 * PAT, PSE36, CLFSH, MMX, FXSR, SSE, SSE2, SS. Not exposed (yet): MCE,
 * MCA (no machine check emulation), MTRR, APIC (no LAPIC emulation
 * for guests yet), ACPI/TM/PBE/DS (thermal & debug store MSRs), HTT.
 */
#define CPUID1_EDX_ALLOWED	0x0f8ba97fU

/*
 * CPUID.7.0:EBX: FSGSBASE(0), BMI1(3), SMEP(7), BMI2(8), ERMS(9),
 * RDSEED(18), ADX(19), SMAP(20), CLFLUSHOPT(23), CLWB(24), SHA(29).
 * All of these work natively in guest mode (VMX and SVM).
 */
#define CPUID7_EBX_ALLOWED	0x219c0389U

/* CPUID.80000001h:ECX: LAHF/SAHF(0), ABM/LZCNT(5), PREFETCHW(8) */
#define CPUID81_ECX_ALLOWED	0x00000121U
/* CPUID.80000001h:EDX: SYSCALL(11), NX(20), 1GB pages(26), LM(29) */
#define CPUID81_EDX_ALLOWED	0x24100800U

#define CPUID_GUEST_MAX_LEAF		0x16
#define CPUID_GUEST_MAX_EXT_LEAF	0x80000008

void x86_guest_cpuid(u32 leaf, u32 subleaf, u64 cr4,
		     u32 *pa, u32 *pb, u32 *pc, u32 *pd)
{
	u32 a = 0, b = 0, c = 0, d = 0;
	u32 host_max;

	/* Query host first. Out of range leaves read as zeros. */
	if (leaf < 0x40000000) {
		cpuid(0, &host_max, &b, &c, &d);
		if (leaf <= host_max && leaf <= CPUID_GUEST_MAX_LEAF)
			cpuid_count(leaf, subleaf, &a, &b, &c, &d);
		else
			a = b = c = d = 0;
	} else if (leaf >= 0x80000000) {
		cpuid(0x80000000, &host_max, &b, &c, &d);
		if (leaf <= host_max && leaf <= CPUID_GUEST_MAX_EXT_LEAF)
			cpuid_count(leaf, subleaf, &a, &b, &c, &d);
		else
			a = b = c = d = 0;
	}

	switch (leaf) {
	case 0x0:
		/* Max standard leaf, vendor string is kept */
		if (a > CPUID_GUEST_MAX_LEAF)
			a = CPUID_GUEST_MAX_LEAF;
		break;

	case 0x1:
		/*
		 * EBX: keep brand index and CLFLUSH line size, report one
		 * logical processor with initial APIC ID 0 (UP guest).
		 */
		b = (b & 0x0000ffff) | (1 << 16);
		if (x86_guest_xcr0_mask) {
			/* OSXSAVE mirrors the guest's own CR4, not ours */
			c &= (CPUID1_ECX_ALLOWED | CPUID1_ECX_XSAVE_SET);
			if (!(x86_guest_xcr0_mask & XSTATE_AVX))
				c &= ~(CPUID1_ECX_AVX | CPUID1_ECX_FMA |
				       CPUID1_ECX_F16C);
			if (cr4 & X86_CR4_OSXSAVE)
				c |= CPUID1_ECX_OSXSAVE;
		} else {
			c &= CPUID1_ECX_ALLOWED;
		}
		c |= CPUID1_ECX_HYPERVISOR;
		d &= CPUID1_EDX_ALLOWED;
		break;

	case 0x2:
		/* Legacy cache/TLB descriptors: harmless */
		break;

	case 0x4:
		/* Deterministic cache parameters: describe a single core */
		a &= ~(0x3fU << 26);	/* cores per package - 1 = 0 */
		a &= ~(0xfffU << 14);	/* threads sharing cache - 1 = 0 */
		break;

	case 0x7:
		if (subleaf == 0) {
			a = 0;			/* no further subleaves */
			b &= CPUID7_EBX_ALLOWED |
			     ((x86_guest_xcr0_mask & XSTATE_AVX) ?
			      CPUID7_EBX_AVX2 : 0);
			c = 0;
			d = 0;
		} else {
			a = b = c = d = 0;
		}
		break;

	case 0xd:
		/*
		 * XSAVE state enumeration, limited to the components in
		 * x86_guest_xcr0_mask. The guest's XCR0 is loaded whenever
		 * it runs, so the host's "size for enabled features" values
		 * (subleaf 0 EBX) already describe the guest.
		 */
		if (!x86_guest_xcr0_mask) {
			a = b = c = d = 0;
		} else if (subleaf == 0) {
			a = (u32)x86_guest_xcr0_mask;
			d = 0;
			/* Max size over all offered components */
			c = (x86_guest_xcr0_mask & XSTATE_AVX) ?
				(576 + 256) : 576;
		} else if (subleaf == 1) {
			/* XSAVEOPT only: no XSAVES/XSS, no XSAVEC */
			a &= 0x1;
			b = c = d = 0;
		} else if (subleaf < 64 &&
			   (x86_guest_xcr0_mask & (1ULL << subleaf))) {
			/* Size/offset of an offered component: as is */
		} else {
			a = b = c = d = 0;
		}
		break;

	case 0x15:	/* TSC / core crystal clock ratio */
	case 0x16:	/* Processor frequency information */
		/*
		 * Passed through so that the guest knows the TSC frequency
		 * without calibrating it against emulated timers.
		 */
		break;

	case 0x80000000:
		if (a > CPUID_GUEST_MAX_EXT_LEAF)
			a = CPUID_GUEST_MAX_EXT_LEAF;
		b = c = d = 0;
		break;

	case 0x80000001:
		a = b = 0;
		c &= CPUID81_ECX_ALLOWED;
		d &= CPUID81_EDX_ALLOWED;
		break;

	case 0x80000002:	/* Processor brand string */
	case 0x80000003:
	case 0x80000004:
	case 0x80000006:	/* L2 cache information */
		break;

	case 0x80000007:
		/* Only advertise the invariant TSC */
		a = b = c = 0;
		d &= (1U << 8);
		break;

	case 0x80000008:
		/* Physical/linear address sizes */
		a &= 0xffff;
		b = c = d = 0;
		break;

	default:
		/*
		 * Monitor/MWAIT (5), thermal (6), perfmon (0xa), topology
		 * (0xb/0x1f), RDT, SGX, PT, hypervisor range
		 * (0x40000000+) and anything unknown: not available.
		 */
		a = b = c = d = 0;
		break;
	}

	*pa = a;
	*pb = b;
	*pc = c;
	*pd = d;
}
