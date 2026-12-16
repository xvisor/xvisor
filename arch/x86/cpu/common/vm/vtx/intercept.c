/**
 * Copyright (c) 2015 Himanshu Chauhan.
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
 * @file intercept.c
 * @author Himanshu Chauhan (hschauhan@nulltrace.org)
 * @brief VMX intercept (VM exit) handling code.
 *
 * Every VM exit lands in vmx_vcpu_exit(). It is called from the
 * software interrupt that follows the VM exit (see
 * arch_guest_handle_vm_exit()), i.e. in scheduler IRQ context, so that
 * handlers may block the vCPU (HLT) or let the scheduler preempt it.
 *
 * Design rules:
 *  - The guest owns everything that VMX lets it own natively (page
 *    tables via EPT, most CR bits, segment state, FPU, ...).
 *  - Anything that would touch real hardware (port I/O, most MSRs) is
 *    intercepted and either emulated or made to behave like absent
 *    hardware, exactly as on a bare PC with nothing plugged in.
 *  - Errors that the guest could cause itself result in a fault being
 *    injected into the guest (#GP/#UD), not in the guest being killed.
 */
#include <vmm_error.h>
#include <vmm_types.h>
#include <vmm_stdio.h>
#include <vmm_host_aspace.h>
#include <vmm_guest_aspace.h>
#include <vmm_vcpu_irq.h>
#include <vmm_devemu.h>
#include <vmm_manager.h>
#include <vmm_main.h>
#include <libs/stringlib.h>
#include <cpu_vm.h>
#include <cpu_msr.h>
#include <cpu_features.h>
#include <processor.h>
#include <arch_guest_helper.h>
#include <vm/vmcs.h>
#include <vm/vmx.h>
#include <vm/ept.h>
#include <vm/vmx_intercept.h>
#include <vm/vmx_emulate.h>
#include <x86_debug_log.h>

DEFINE_X86_DEBUG_LOG_SUBSYS_LEVEL(vtx_intercept, X86_DEBUG_LOG_LVL_INFO);

/* IMS: Table 30-1 Section 30.4 */
static char *ins_err_str[] = {
	"Index zero invalid\n",
	"VMCALL executed in VMX root operation",
	"VMCLEAR with invalid physical address",
	"VMCLEAR with VMXON pointer",
	"VMLAUNCH with non-clear VMCS",
	"VMRESUME with non-launched VMCS",
	"VMRESUME after VMXOFF (VMXOFF and VMXON between VMLAUNCH and VMRESUME)",
	"VM entry with invalid control field(s)",
	"VM entry with invalid host-state field(s)",
	"VMPTRLD with invalid physical address",
	"VMPTRLD with VMXON pointer",
	"VMPTRLD with incorrect VMCS revision identifier",
	"VMREAD/VMWRITE from/to unsupported VMCS component",
	"VMWRITE to read-only VMCS component",
	"Undefined error code",
	"VMXON executed in VMX root operation",
	"VM entry with invalid executive-VMCS pointer",
	"VM entry with non-launched executive VMCS",
	"VM entry with executive-VMCS pointer not VMXON pointer",
	"VMCALL with non-clear VMCS",
	"VMCALL with invalid VM-exit control fields",
	"Undefined error code",
	"VMCALL with incorrect MSEG revision identifier",
	"VMXOFF under dual-monitor treatment of SMIs and SMM",
	"VMCALL with invalid SMM-monitor features",
	"VM entry with invalid VM-execution control fields in executive VMCS",
	"VM entry with events blocked by MOV SS",
	"Undefined error code",
	"Invalid operand to INVEPT/INVVPID"
};

/* Exception vectors used for injection */
#define X86_VEC_UD		6
#define X86_VEC_GP		13

/* Event types in the interruption-information fields */
#define INTR_TYPE_EXT_INTR	(0 << 8)
#define INTR_TYPE_NMI		(2 << 8)
#define INTR_TYPE_HARD_EXCEPT	(3 << 8)
#define INTR_TYPE_SOFT_INTR	(4 << 8)
#define INTR_TYPE_PRIV_SW_EXCEPT (5 << 8)
#define INTR_TYPE_SOFT_EXCEPT	(6 << 8)

/* Guest interruptibility state: blocking by STI and by MOV SS */
#define GUEST_INTR_STATE_STI	0x1
#define GUEST_INTR_STATE_MOV_SS	0x2

/*
 * ---------------------------------------------------------------------
 * Small helpers
 * ---------------------------------------------------------------------
 */

/*
 * Retire the instruction that caused the VM exit. The length is only
 * valid for exits caused by instruction execution. Executing an
 * instruction also ends any STI / MOV SS interrupt shadow.
 */
static void vmx_skip_instruction(struct vcpu_hw_context *context)
{
	u64 intr_state;

	__vmwrite(GUEST_RIP, VMX_GUEST_NEXT_RIP(context));

	intr_state = vmr(GUEST_INTERRUPTIBILITY_INFO);
	if (intr_state & (GUEST_INTR_STATE_STI | GUEST_INTR_STATE_MOV_SS))
		__vmwrite(GUEST_INTERRUPTIBILITY_INFO,
			  intr_state & ~(GUEST_INTR_STATE_STI
					 | GUEST_INTR_STATE_MOV_SS));
}

/**
 * vmx_inject_exception - queue a hardware exception for the next entry
 *
 * In real mode exceptions never push an error code, and VM entry fails
 * if we ask for one, so the error code is dropped there.
 */
void vmx_inject_exception(struct vcpu_hw_context *context, u32 vector,
			  bool has_err, u32 err)
{
	u32 info = vector | INTR_TYPE_HARD_EXCEPT | INTR_INFO_VALID_MASK;

	if (!(context->vmx_cr0_shadow & X86_CR0_PE))
		has_err = FALSE;

	if (has_err) {
		info |= INTR_INFO_DELIVER_CODE_MASK;
		__vmwrite(VM_ENTRY_EXCEPTION_ERROR_CODE, err);
	}

	__vmwrite(VM_ENTRY_INTR_INFO_FIELD, info);
}

static inline void vmx_inject_gp(struct vcpu_hw_context *context)
{
	vmx_inject_exception(context, X86_VEC_GP, TRUE, 0);
}

static inline void vmx_inject_ud(struct vcpu_hw_context *context)
{
	vmx_inject_exception(context, X86_VEC_UD, FALSE, 0);
}

/*
 * If the VM exit happened while the processor was delivering an event
 * through the guest IDT (e.g. the IDT, the handler's stack or its code
 * page caused an EPT violation), the event was not delivered and must
 * be injected again once we resume the guest. This matters a lot to us
 * since guest memory is mapped lazily on first touch.
 */
static void vmx_requeue_idt_vectoring_event(void)
{
	u32 info = vmr(IDT_VECTORING_INFO_FIELD);
	u32 type;

	if (!(info & INTR_INFO_VALID_MASK))
		return;

	type = info & INTR_INFO_INTR_TYPE_MASK;

	if (info & INTR_INFO_DELIVER_CODE_MASK)
		__vmwrite(VM_ENTRY_EXCEPTION_ERROR_CODE,
			  vmr(IDT_VECTORING_ERROR_CODE));

	/* Software events need the length of the instruction (INT n) */
	if (type == INTR_TYPE_SOFT_INTR || type == INTR_TYPE_SOFT_EXCEPT ||
	    type == INTR_TYPE_PRIV_SW_EXCEPT)
		__vmwrite(VM_ENTRY_INSTRUCTION_LEN,
			  vmr(VM_EXIT_INSTRUCTION_LEN));

	/* Bit 12 is undefined in IDT vectoring info, must be 0 on entry */
	__vmwrite(VM_ENTRY_INTR_INFO_FIELD,
		  info & ~INTR_INFO_NMI_UNBLOCKED_BY_IRET);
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
/* Offered only when the host supports XSAVE (vmx_guest_xcr0_mask) */
#define CPUID1_ECX_FMA		(1U << 12)
#define CPUID1_ECX_XSAVE	(1U << 26)
#define CPUID1_ECX_OSXSAVE	(1U << 27)
#define CPUID1_ECX_AVX		(1U << 28)
#define CPUID1_ECX_F16C		(1U << 29)
#define CPUID1_ECX_XSAVE_SET	(CPUID1_ECX_FMA | CPUID1_ECX_XSAVE	\
				 | CPUID1_ECX_AVX | CPUID1_ECX_F16C)
#define CPUID7_EBX_AVX2		(1U << 5)
#define XSTATE_AVX		(1ULL << 2)

#define CPUID1_ECX_ALLOWED	(CPUID1_ECX_SSE3 | CPUID1_ECX_PCLMUL	\
				 | CPUID1_ECX_SSSE3 | CPUID1_ECX_CX16	\
				 | CPUID1_ECX_SSE41 | CPUID1_ECX_SSE42	\
				 | CPUID1_ECX_MOVBE | CPUID1_ECX_POPCNT	\
				 | CPUID1_ECX_AES | CPUID1_ECX_RDRAND)

/*
 * CPUID.1:EDX: FPU, VME, DE, PSE, TSC, MSR, PAE, CX8, SEP, PGE, CMOV,
 * PAT, PSE36, CLFSH, MMX, FXSR, SSE, SSE2, SS. Not exposed (yet): MCE,
 * MCA (no machine check emulation), MTRR, APIC (no LAPIC emulation
 * for VMX guests yet), ACPI/TM/PBE/DS (thermal & debug store MSRs), HTT.
 */
#define CPUID1_EDX_ALLOWED	0x0f8ba97fU

/*
 * CPUID.7.0:EBX: FSGSBASE(0), BMI1(3), SMEP(7), BMI2(8), ERMS(9),
 * RDSEED(18), ADX(19), SMAP(20), CLFLUSHOPT(23), CLWB(24), SHA(29).
 * All of these work natively in VMX non-root operation.
 */
#define CPUID7_EBX_ALLOWED	0x219c0389U

/* CPUID.80000001h:ECX: LAHF/SAHF(0), ABM/LZCNT(5), PREFETCHW(8) */
#define CPUID81_ECX_ALLOWED	0x00000121U
/* CPUID.80000001h:EDX: SYSCALL(11), NX(20), 1GB pages(26), LM(29) */
#define CPUID81_EDX_ALLOWED	0x24100800U

#define CPUID_GUEST_MAX_LEAF		0x16
#define CPUID_GUEST_MAX_EXT_LEAF	0x80000008

static void vmx_handle_cpuid(struct vcpu_hw_context *context)
{
	u32 leaf = (u32)context->g_regs[GUEST_REGS_RAX];
	u32 subleaf = (u32)context->g_regs[GUEST_REGS_RCX];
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
		if (vmx_guest_xcr0_mask) {
			/* OSXSAVE mirrors the guest's own CR4, not ours */
			c &= (CPUID1_ECX_ALLOWED | CPUID1_ECX_XSAVE_SET);
			if (!(vmx_guest_xcr0_mask & XSTATE_AVX))
				c &= ~(CPUID1_ECX_AVX | CPUID1_ECX_FMA |
				       CPUID1_ECX_F16C);
			if (context->vmx_cr4_shadow & X86_CR4_OSXSAVE)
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
			     ((vmx_guest_xcr0_mask & XSTATE_AVX) ?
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
		 * vmx_guest_xcr0_mask. The guest's XCR0 is loaded whenever
		 * it runs, so the host's "size for enabled features" values
		 * (subleaf 0 EBX) already describe the guest.
		 */
		if (!vmx_guest_xcr0_mask) {
			a = b = c = d = 0;
		} else if (subleaf == 0) {
			a = (u32)vmx_guest_xcr0_mask;
			d = 0;
			/* Max size over all offered components */
			c = (vmx_guest_xcr0_mask & XSTATE_AVX) ?
				(576 + 256) : 576;
		} else if (subleaf == 1) {
			/* XSAVEOPT only: no XSAVES/XSS, no XSAVEC */
			a &= 0x1;
			b = c = d = 0;
		} else if (subleaf < 64 &&
			   (vmx_guest_xcr0_mask & (1ULL << subleaf))) {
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

	context->g_regs[GUEST_REGS_RAX] = a;
	context->g_regs[GUEST_REGS_RBX] = b;
	context->g_regs[GUEST_REGS_RCX] = c;
	context->g_regs[GUEST_REGS_RDX] = d;

	vmx_skip_instruction(context);
}

/*
 * ---------------------------------------------------------------------
 * Control registers
 * ---------------------------------------------------------------------
 */

/* Read the 4 PAE PDPTEs from guest memory into the VMCS. */
static int vmx_load_pdptrs(struct vcpu_hw_context *context, u64 cr3)
{
	struct vmm_guest *guest = x86_vcpu_hw_context_guest(context);
	u64 pdpte[4];
	int i;

	if (vmm_guest_memory_read(guest, cr3 & 0xffffffe0ULL, pdpte,
				  sizeof(pdpte), TRUE) != sizeof(pdpte))
		return VMM_EFAIL;

	for (i = 0; i < 4; i++)
		__vmwrite(GUEST_PDPTR0 + 2 * i, pdpte[i]);

	return VMM_OK;
}

/* Keep "IA-32e mode guest" entry control equal to EFER.LMA */
static void vmx_update_long_mode(struct vcpu_hw_context *context, u64 efer)
{
	u32 entry = context->vmx_entry_ctls;

	if (efer & EFER_LMA)
		entry |= VM_ENTRY_IA32E_MODE;
	else
		entry &= ~VM_ENTRY_IA32E_MODE;

	__vmwrite(GUEST_IA32_EFER, efer);

	if (entry != context->vmx_entry_ctls) {
		context->vmx_entry_ctls = entry;
		__vmwrite(VM_ENTRY_CONTROLS, entry);
	}

	context->g_efer = efer;
}

/**
 * vmx_set_cr0 - emulate a guest write to CR0
 *
 * Only writes changing hypervisor owned bits (NE, PG) exit. The paging
 * enable/disable transitions are where long mode is activated or left:
 * CR0.PG 0->1 with EFER.LME=1 sets EFER.LMA, the reverse clears it.
 *
 * Returns VMM_OK, or VMM_EINVALID if #GP was injected.
 */
static int vmx_set_cr0(struct vcpu_hw_context *context, u64 val)
{
	u64 old = context->vmx_cr0_shadow;
	u64 efer = vmr(GUEST_IA32_EFER);

	/* Bits 63:32 are reserved, PG requires PE */
	if ((val >> 32) || ((val & X86_CR0_PG) && !(val & X86_CR0_PE)) ||
	    ((val & X86_CR0_NW) && !(val & X86_CR0_CD))) {
		vmx_inject_gp(context);
		return VMM_EINVALID;
	}

	if ((val & X86_CR0_PG) && !(old & X86_CR0_PG)) {
		if (efer & EFER_LME) {
			/* Long mode activation requires PAE */
			if (!(context->vmx_cr4_shadow & X86_CR4_PAE)) {
				vmx_inject_gp(context);
				return VMM_EINVALID;
			}
			vmx_update_long_mode(context, efer | EFER_LMA);
		} else if (context->vmx_cr4_shadow & X86_CR4_PAE) {
			/* Legacy PAE paging: processor caches PDPTEs */
			vmx_load_pdptrs(context, vmr(GUEST_CR3));
		}
	} else if (!(val & X86_CR0_PG) && (old & X86_CR0_PG) &&
		   (efer & EFER_LMA)) {
		vmx_update_long_mode(context, efer & ~EFER_LMA);
	}

	context->vmx_cr0_shadow = val;
	context->g_cr0 = val;
	__vmwrite(CR0_READ_SHADOW, val);
	__vmwrite(GUEST_CR0, vmx_guest_real_cr0(val));

	return VMM_OK;
}

/*
 * Guest write to CR4. Only an attempt to set VMXE exits (it is the only
 * hypervisor owned bit) and VMX isn't offered to the guest.
 */
static int vmx_set_cr4(struct vcpu_hw_context *context, u64 val)
{
	if (val & X86_CR4_VMXE) {
		vmx_inject_gp(context);
		return VMM_EINVALID;
	}

	context->vmx_cr4_shadow = val;
	context->g_cr4 = val;
	__vmwrite(CR4_READ_SHADOW, val);
	__vmwrite(GUEST_CR4, vmx_guest_real_cr4(val));

	return VMM_OK;
}

static int vmx_handle_crx_exit(struct vcpu_hw_context *context)
{
	u64 qual = VMX_GUEST_EQ(context);
	u32 cr = qual & 0xf;
	u32 type = (qual >> 4) & 0x3;
	int reg = (qual >> 8) & 0xf;
	u64 val;

	switch (type) {
	case 0: /* MOV to CR */
		val = vmx_get_gpr(context, reg);
		switch (cr) {
		case 0:
			if (vmx_set_cr0(context, val) != VMM_OK)
				return VMM_OK; /* #GP injected */
			break;
		case 3:
			/* Only exits if CR3 exiting is forced on */
			__vmwrite(GUEST_CR3, val);
			if ((context->vmx_cr0_shadow & X86_CR0_PG) &&
			    (context->vmx_cr4_shadow & X86_CR4_PAE) &&
			    !(vmr(GUEST_IA32_EFER) & EFER_LMA))
				vmx_load_pdptrs(context, val);
			break;
		case 4:
			if (vmx_set_cr4(context, val) != VMM_OK)
				return VMM_OK; /* #GP injected */
			break;
		case 8:
			/*
			 * Task priority. Only relevant once a LAPIC is
			 * emulated; for now just remember it.
			 */
			if (val & ~0xfULL) {
				vmx_inject_gp(context);
				return VMM_OK;
			}
			context->g_cr8 = val;
			break;
		default:
			vmx_inject_ud(context);
			return VMM_OK;
		}
		break;

	case 1: /* MOV from CR (only CR3/CR8 can exit) */
		switch (cr) {
		case 3:
			vmx_set_gpr(context, reg, vmr(GUEST_CR3));
			break;
		case 8:
			vmx_set_gpr(context, reg, context->g_cr8);
			break;
		default:
			vmx_inject_ud(context);
			return VMM_OK;
		}
		break;

	case 2: /* CLTS */
		val = context->vmx_cr0_shadow & ~X86_CR0_TS;
		vmx_set_cr0(context, val);
		break;

	case 3: /* LMSW: loads CR0[3:0], but can't clear PE */
		val = (qual >> 16) & 0xf;
		val = (context->vmx_cr0_shadow & ~0xeULL) | val;
		if (vmx_set_cr0(context, val) != VMM_OK)
			return VMM_OK;
		break;
	}

	vmx_skip_instruction(context);

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * MSRs
 * ---------------------------------------------------------------------
 *
 * Everything reaching here was intercepted by the MSR bitmap. MSRs
 * which are part of the VMCS guest area or of the MSR switch area are
 * normally passed through and don't exit; they are still handled here
 * for completeness. Unknown MSRs raise #GP like on a CPU which doesn't
 * implement them. Linux accesses optional MSRs with rdmsr_safe() and
 * handles the fault gracefully.
 */
#define MSR_IA32_PLATFORM_ID_IDX	0x00000017
#define MSR_IA32_FEATURE_CONTROL_IDX	0x0000003a
#define MSR_IA32_BIOS_UPDT_TRIG_IDX	0x00000079
#define MSR_IA32_MTRRCAP_IDX		0x000000fe
#define MSR_IA32_MCG_STATUS_IDX		0x0000017a
#define MSR_MTRR_FIRST			0x00000200
#define MSR_MTRR_LAST			0x000002ff

/* Report each unhandled MSR only a limited number of times */
static u32 vmx_unknown_msr_logs;

static int vmx_handle_rdmsr(struct vcpu_hw_context *context)
{
	u32 msr = (u32)context->g_regs[GUEST_REGS_RCX];
	u64 val = 0;

	switch (msr) {
	case MSR_EFER:
		val = vmr(GUEST_IA32_EFER);
		break;
	case MSR_FS_BASE:
		val = vmr(GUEST_FS_BASE);
		break;
	case MSR_GS_BASE:
		val = vmr(GUEST_GS_BASE);
		break;
	case MSR_IA32_SYSENTER_CS:
		val = vmr(GUEST_SYSENTER_CS);
		break;
	case MSR_IA32_SYSENTER_ESP:
		val = vmr(GUEST_SYSENTER_ESP);
		break;
	case MSR_IA32_SYSENTER_EIP:
		val = vmr(GUEST_SYSENTER_EIP);
		break;
	case MSR_IA32_CR_PAT:
		val = vmr(GUEST_IA32_PAT);
		break;
	case MSR_IA32_TSC:
		rdtscll(val);
		val += vmr(TSC_OFFSET);
		break;
	case MSR_IA32_APICBASE:
		/* Default base, bootstrap processor, APIC globally off */
		val = 0xfee00000ULL | (1ULL << 8);
		break;
	case MSR_IA32_MISC_ENABLE:
		/* Fast strings; BTS and PEBS unavailable */
		val = (1ULL << 0) | (1ULL << 11) | (1ULL << 12);
		break;
	case MSR_IA32_FEATURE_CONTROL_IDX:
		/* Locked with VMX disabled */
		val = 0x1;
		break;
	case MSR_IA32_PLATFORM_ID_IDX:
	case MSR_IA32_UCODE_REV:
	case MSR_IA32_MTRRCAP_IDX:
	case MSR_IA32_MCG_CAP:
	case MSR_IA32_MCG_STATUS_IDX:
		val = 0;
		break;
	default:
		if (msr >= MSR_MTRR_FIRST && msr <= MSR_MTRR_LAST) {
			val = 0;
			break;
		}
		if (!vmx_read_guest_msr(context, msr, &val))
			break;
		if (vmx_unknown_msr_logs++ < 32)
			vmm_printf("%s: RDMSR 0x%x not emulated, #GP\n",
				   context->assoc_vcpu->name, msr);
		vmx_inject_gp(context);
		return VMM_OK;
	}

	context->g_regs[GUEST_REGS_RAX] = (u32)val;
	context->g_regs[GUEST_REGS_RDX] = (u32)(val >> 32);
	vmx_skip_instruction(context);

	return VMM_OK;
}

static int vmx_handle_wrmsr(struct vcpu_hw_context *context)
{
	u32 msr = (u32)context->g_regs[GUEST_REGS_RCX];
	u64 val = ((context->g_regs[GUEST_REGS_RDX] & 0xffffffffULL) << 32)
		| (context->g_regs[GUEST_REGS_RAX] & 0xffffffffULL);

	switch (msr) {
	case MSR_EFER:
		/* Only SCE, LME and NXE are writable; LMA is read only */
		if (val & ~(u64)(EFER_SCE | EFER_LME | EFER_LMA | EFER_NX)) {
			vmx_inject_gp(context);
			return VMM_OK;
		}
		/* LME can't change while paging is on */
		if ((context->vmx_cr0_shadow & X86_CR0_PG) &&
		    ((val ^ vmr(GUEST_IA32_EFER)) & EFER_LME)) {
			vmx_inject_gp(context);
			return VMM_OK;
		}
		val &= ~(u64)EFER_LMA;
		val |= vmr(GUEST_IA32_EFER) & EFER_LMA;
		vmx_update_long_mode(context, val);
		break;
	case MSR_FS_BASE:
		__vmwrite(GUEST_FS_BASE, val);
		break;
	case MSR_GS_BASE:
		__vmwrite(GUEST_GS_BASE, val);
		break;
	case MSR_IA32_SYSENTER_CS:
		__vmwrite(GUEST_SYSENTER_CS, val);
		break;
	case MSR_IA32_SYSENTER_ESP:
		__vmwrite(GUEST_SYSENTER_ESP, val);
		break;
	case MSR_IA32_SYSENTER_EIP:
		__vmwrite(GUEST_SYSENTER_EIP, val);
		break;
	case MSR_IA32_CR_PAT:
		__vmwrite(GUEST_IA32_PAT, val);
		break;
	case MSR_IA32_TSC:
	case MSR_IA32_APICBASE:
	case MSR_IA32_MISC_ENABLE:
	case MSR_IA32_UCODE_REV:
	case MSR_IA32_BIOS_UPDT_TRIG_IDX:
	case MSR_IA32_MCG_STATUS_IDX:
		/* Accepted and ignored */
		break;
	default:
		if (msr >= MSR_MTRR_FIRST && msr <= MSR_MTRR_LAST)
			break;
		if (!vmx_write_guest_msr(context, msr, val))
			break;
		if (vmx_unknown_msr_logs++ < 32)
			vmm_printf("%s: WRMSR 0x%x <- 0x%"PRIx64" not "
				   "emulated, #GP\n",
				   context->assoc_vcpu->name, msr, val);
		vmx_inject_gp(context);
		return VMM_OK;
	}

	vmx_skip_instruction(context);

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * Port I/O
 * ---------------------------------------------------------------------
 */

/* Bochs/QEMU debug console port. SeaBIOS logs here by default. */
#define DEBUGCON_PORT		0x402
#define DEBUGCON_READBACK	0xe9	/* value read back from the port */

/*
 * Emit one character written to the debug console port. Characters are
 * collected into lines so that the output isn't interleaved with the
 * hypervisor's own messages in the middle of a line.
 */
static void vmx_debugcon_putc(struct vcpu_hw_context *context, char ch)
{
	if (ch == '\r')
		return;

	if (ch != '\n' &&
	    context->dbgcon_len < (int)sizeof(context->dbgcon_buf) - 1) {
		context->dbgcon_buf[context->dbgcon_len++] = ch;
		return;
	}

	context->dbgcon_buf[context->dbgcon_len] = '\0';
	vmm_printf("[%s/debugcon] %s\n", context->assoc_vcpu->guest->name,
		   context->dbgcon_buf);
	context->dbgcon_len = 0;
	if (ch != '\n')
		context->dbgcon_buf[context->dbgcon_len++] = ch;
}

/*
 * Is there an emulated device behind this I/O port? The device
 * emulation core halts the vCPU when asked to emulate an access nobody
 * claims, which is right for platforms where that means a broken
 * guest. A PC however probes lots of legacy ports that may or may not
 * be populated, so we check first.
 */
static bool vmx_port_has_device(struct vcpu_hw_context *context, u32 port)
{
	return vmm_guest_find_region(context->assoc_vcpu->guest, port,
				     VMM_REGION_VIRTUAL | VMM_REGION_IO,
				     FALSE) != NULL;
}

/*
 * Perform a single port read/write on the device emulators. Ports with
 * no device behave like an empty ISA bus: reads return all ones and
 * writes go nowhere.
 */
static u32 vmx_port_read(struct vcpu_hw_context *context, u32 port,
			 u32 size)
{
	u32 val = 0;

	/*
	 * QEMU's debugcon reads back 0xe9. Firmware (SeaBIOS) checks this
	 * to decide whether to emit its debug log on the port.
	 */
	if (port == DEBUGCON_PORT && !vmx_port_has_device(context, port))
		return DEBUGCON_READBACK;

	if (!vmx_port_has_device(context, port) ||
	    vmm_devemu_emulate_ioread(context->assoc_vcpu, port, &val, size,
				      VMM_DEVEMU_NATIVE_ENDIAN) != VMM_OK)
		val = 0xffffffff;

	return val;
}

static void vmx_port_write(struct vcpu_hw_context *context, u32 port,
			   u32 size, u32 val)
{
	if (vmx_port_has_device(context, port)) {
		vmm_devemu_emulate_iowrite(context->assoc_vcpu, port, &val,
					   size, VMM_DEVEMU_NATIVE_ENDIAN);
		return;
	}

	if (port == DEBUGCON_PORT)
		vmx_debugcon_putc(context, (char)val);
	/* POST codes and writes to absent devices are dropped */
}

/*
 * String I/O (INS/OUTS, optionally REP prefixed). The processor gives
 * us the linear address of the first element; the address size and the
 * direction flag tell how RSI/RDI and RCX evolve.
 */
static int vmx_handle_string_io(struct vcpu_hw_context *context,
				u32 port, u32 size, bool in, bool rep)
{
	u64 instr_info = vmr(VMX_INSTRUCTION_INFO);
	u64 lin = vmr(GUEST_LINEAR_ADDRESS);
	bool df = !!(vmr(GUEST_RFLAGS) & X86_EFLAGS_DF);
	int idx_reg = in ? GUEST_REGS_RDI : GUEST_REGS_RSI;
	u64 addr_mask, count, idx, rcx;
	u32 val;
	s64 step;

	/* Address size: bits 9:7 of the instruction info (0:16 1:32 2:64) */
	switch ((instr_info >> 7) & 0x7) {
	case 0:
		addr_mask = 0xffffULL;
		break;
	case 1:
		addr_mask = 0xffffffffULL;
		break;
	default:
		addr_mask = ~0ULL;
		break;
	}

	rcx = context->g_regs[GUEST_REGS_RCX];
	count = rep ? (rcx & addr_mask) : 1;
	step = df ? -(s64)size : (s64)size;
	idx = context->g_regs[idx_reg];

	for (; count; count--) {
		if (in) {
			val = vmx_port_read(context, port, size);
			if (vmx_write_guest_linear(context, lin, &val, size))
				goto fault;
		} else {
			val = 0;
			if (vmx_read_guest_linear(context, lin, &val, size))
				goto fault;
			vmx_port_write(context, port, size, val);
		}

		lin += step;
		idx = (idx & ~addr_mask) | ((idx + step) & addr_mask);
		if (rep)
			rcx = (rcx & ~addr_mask) | ((rcx - 1) & addr_mask);
	}

	context->g_regs[idx_reg] = idx;
	context->g_regs[GUEST_REGS_RCX] = rcx;
	vmx_skip_instruction(context);

	return VMM_OK;

fault:
	/* Memory operand not reachable; commit progress and fault */
	context->g_regs[idx_reg] = idx;
	context->g_regs[GUEST_REGS_RCX] = rcx;
	vmm_printf("%s: string I/O to unmapped linear 0x%"PRIx64"\n",
		   context->assoc_vcpu->name, lin);
	vmx_inject_gp(context);

	return VMM_OK;
}

static int vmx_handle_io_instruction_exit(struct vcpu_hw_context *context)
{
	vmx_io_exit_qualification_t ioe;
	u32 size, port, val;
	u64 rax;

	ioe.val = VMX_GUEST_EQ(context);
	size = ioe.bits.io_size + 1;	/* encoded as size - 1 */
	port = ioe.bits.port;

	if (ioe.bits.str_inst)
		return vmx_handle_string_io(context, port, size,
					    ioe.bits.direction,
					    ioe.bits.rep_prefix);

	rax = context->g_regs[GUEST_REGS_RAX];

	if (ioe.bits.direction) {
		/* IN: AL/AX are merged, EAX zero extends into RAX */
		val = vmx_port_read(context, port, size);
		switch (size) {
		case 1:
			rax = (rax & ~0xffULL) | (val & 0xff);
			break;
		case 2:
			rax = (rax & ~0xffffULL) | (val & 0xffff);
			break;
		default:
			rax = val;
			break;
		}
		context->g_regs[GUEST_REGS_RAX] = rax;
	} else {
		val = (u32)rax;
		if (size == 1)
			val &= 0xff;
		else if (size == 2)
			val &= 0xffff;
		vmx_port_write(context, port, size, val);
	}

	vmx_skip_instruction(context);

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * EPT violations: lazy guest memory mapping and MMIO
 * ---------------------------------------------------------------------
 */

/*
 * Try to back the 2MB aligned guest physical block around @gpa with
 * one 2MB EPT page. This only works when the whole block belongs to
 * one RAM/ROM region and the host backing is 2MB aligned as well.
 */
static int vmx_try_map_2m(struct vcpu_hw_context *context,
			  physical_addr_t gpa)
{
	struct vmm_guest *guest = x86_vcpu_hw_context_guest(context);
	physical_addr_t g2 = gpa & ~(SZ_2M - 1), h2;
	physical_size_t avail;
	u32 flags;

	if (!cpu_has_vmx_ept_2MB)
		return VMM_ENOTSUPP;

	if (vmm_guest_physical_map(guest, g2, SZ_2M, &h2, &avail, &flags))
		return VMM_ENOTAVAIL;

	if (avail < SZ_2M || (h2 & (SZ_2M - 1)) ||
	    !(flags & VMM_REGION_REAL) || !(flags & VMM_REGION_MEMORY))
		return VMM_ENOTAVAIL;

	/* Lazily mapped regions may still be split between two banks */
	if (vmm_guest_physical_map(guest, g2 + SZ_2M - VMM_PAGE_SIZE,
				   VMM_PAGE_SIZE, &gpa, &avail, &flags) ||
	    gpa != h2 + SZ_2M - VMM_PAGE_SIZE)
		return VMM_ENOTAVAIL;

	return ept_create_pte_map(context, g2, h2, EPT_PAGE_SIZE_2M,
				  EPT_PROT_READ | EPT_PROT_WRITE
				  | EPT_PROT_EXEC_S);
}

/*
 * NOTE: Xvisor's VMM_PAGE_MASK is the in-page offset mask (0xfff),
 * unlike Linux's PAGE_MASK. Use this to get the page base address.
 */
#define VMX_PAGE_BASE(addr)	((addr) & ~((physical_addr_t)VMM_PAGE_SIZE - 1))

static int vmx_handle_ept_violation(struct vcpu_hw_context *context)
{
	struct vmm_guest *guest = x86_vcpu_hw_context_guest(context);
	physical_addr_t gpa = vmr(GUEST_PHYSICAL_ADDRESS);
	physical_addr_t hpa;
	physical_size_t avail;
	u32 flags;
	int rc;

	rc = vmm_guest_physical_map(guest, VMX_PAGE_BASE(gpa), VMM_PAGE_SIZE,
				    &hpa, &avail, &flags);

	if (rc == VMM_OK && (flags & VMM_REGION_REAL) &&
	    (flags & VMM_REGION_MEMORY)) {
		/*
		 * Guest RAM or ROM (BIOS images are RAM backed and also
		 * writable, the chipset shadow RAM emulation relies on it).
		 * Map it and let the guest retry the access.
		 */
		if (vmx_try_map_2m(context, gpa) == VMM_OK)
			return VMM_OK;

		rc = ept_create_pte_map(context, VMX_PAGE_BASE(gpa),
					VMX_PAGE_BASE(hpa), EPT_PAGE_SIZE_4K,
					EPT_PROT_READ | EPT_PROT_WRITE
					| EPT_PROT_EXEC_S);
		if (rc != VMM_OK)
			X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
				      "EPT map of GPA 0x%"PRIPADDR" -> HPA 0x%"
				      PRIPADDR" failed (%d)\n", gpa, hpa, rc);
		return rc;
	}

	/*
	 * Emulated device memory, or nothing at all at this address. Both
	 * go through the instruction emulator; absent memory reads as
	 * all ones and ignores writes.
	 */
	rc = vmx_emulate_mmio(context, gpa);
	if (rc != VMM_OK)
		X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
			      "MMIO emulation failed at GPA 0x%"PRIPADDR
			      " qual 0x%"PRIx64"\n", gpa, VMX_GUEST_EQ(context));

	return rc;
}

/*
 * ---------------------------------------------------------------------
 * HLT
 * ---------------------------------------------------------------------
 */
static int vmx_handle_hlt(struct vcpu_hw_context *context)
{
	struct vmm_vcpu *vcpu = context->assoc_vcpu;

	vmx_skip_instruction(context);

	if (!(vmr(GUEST_RFLAGS) & X86_EFLAGS_IF)) {
		/*
		 * Halted with interrupts disabled: only NMI/INIT/reset can
		 * wake the processor. Guests do this to stop for good
		 * (panic, power off without ACPI).
		 *
		 * We emulate neither of those wake-ups, so the guest has
		 * stopped for good. Halt it like a powered-off machine
		 * rather than failing the exit, which dumps the whole VMCS
		 * and looks like a hypervisor crash.
		 */
		vmm_printf("%s: %s stopped (halted with interrupts disabled)\n",
			   vcpu->name, vcpu->guest->name);
		vmm_manager_guest_halt(vcpu->guest);
		return VMM_OK;
	}

	/*
	 * Give up the CPU until an interrupt shows up. Interrupts are
	 * injected on the way back into the guest (see vmx.c).
	 */
	if (!arch_guest_intr_pending(vcpu->guest))
		vmm_vcpu_irq_wait_timeout(vcpu, 0);

	return VMM_OK;
}

static int vmx_handle_xsetbv(struct vcpu_hw_context *context);

/*
 * ---------------------------------------------------------------------
 * Exit dispatcher
 * ---------------------------------------------------------------------
 */
static int vmx_handle_vmexit(struct vcpu_hw_context *context, u32 exit_reason)
{
	u32 intr_info;

	switch (exit_reason) {
	case EXIT_REASON_EXCEPTION_NMI:
		/*
		 * No exceptions are intercepted, so this can only be a host
		 * NMI that arrived while the guest was running.
		 */
		intr_info = vmr(VM_EXIT_INTR_INFO);
		if ((intr_info & INTR_INFO_INTR_TYPE_MASK) == INTR_TYPE_NMI) {
			asm volatile("int $2");
			return VMM_OK;
		}
		X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
			      "Unexpected guest exception 0x%x\n", intr_info);
		return VMM_EFAIL;

	case EXIT_REASON_EXTERNAL_INTERRUPT:
		/*
		 * Host interrupt. It is still pending in the LAPIC and
		 * was serviced by the host IDT when interrupts were
		 * re-enabled after the VM exit.
		 */
		return VMM_OK;

	case EXIT_REASON_PENDING_VIRT_INTR:
		/*
		 * Interrupt window opened. The interrupt itself is injected
		 * by the entry path, nothing to do here.
		 */
		return VMM_OK;

	case EXIT_REASON_TRIPLE_FAULT:
		vmm_printf("%s: triple fault\n", context->assoc_vcpu->name);
		return VMM_EFAIL;

	case EXIT_REASON_CPUID:
		vmx_handle_cpuid(context);
		return VMM_OK;

	case EXIT_REASON_HLT:
		return vmx_handle_hlt(context);

	case EXIT_REASON_INVD:
	case EXIT_REASON_WBINVD:
	case EXIT_REASON_PAUSE_INSTRUCTION:
		/* Nothing to emulate: caches are coherent, just retire */
		vmx_skip_instruction(context);
		return VMM_OK;

	case EXIT_REASON_VMCALL:
	case EXIT_REASON_VMCLEAR:
	case EXIT_REASON_VMLAUNCH:
	case EXIT_REASON_VMPTRLD:
	case EXIT_REASON_VMPTRST:
	case EXIT_REASON_VMREAD:
	case EXIT_REASON_VMRESUME:
	case EXIT_REASON_VMWRITE:
	case EXIT_REASON_VMXOFF:
	case EXIT_REASON_VMXON:
	case EXIT_REASON_MWAIT_INSTRUCTION:
	case EXIT_REASON_MONITOR_INSTRUCTION:
		/* Not offered to the guest through CPUID */
		vmx_inject_ud(context);
		return VMM_OK;

	case EXIT_REASON_XSETBV:
		return vmx_handle_xsetbv(context);

	case EXIT_REASON_CR_ACCESS:
		return vmx_handle_crx_exit(context);

	case EXIT_REASON_IO_INSTRUCTION:
		return vmx_handle_io_instruction_exit(context);

	case EXIT_REASON_MSR_READ:
		return vmx_handle_rdmsr(context);

	case EXIT_REASON_MSR_WRITE:
		return vmx_handle_wrmsr(context);

	case EXIT_REASON_EPT_VIOLATION:
		return vmx_handle_ept_violation(context);

	case EXIT_REASON_EPT_MISCONFIG:
		X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
			      "EPT misconfiguration at GPA 0x%"PRIx64"\n",
			      vmr(GUEST_PHYSICAL_ADDRESS));
		return VMM_EFAIL;

	default:
		X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
			      "Unhandled VM exit reason %d\n", exit_reason);
		return VMM_EFAIL;
	}
}

/*
 * XSETBV: set an extended control register. Only XCR0 exists. The
 * hardware already checked CPL and CR4.OSXSAVE (those faults have
 * priority over the VM exit); we check the value as the SDM requires
 * and keep it as the vCPU's XCR0, loaded before every VM entry.
 */
static int vmx_handle_xsetbv(struct vcpu_hw_context *context)
{
	u32 index = (u32)context->g_regs[GUEST_REGS_RCX];
	u64 val = ((context->g_regs[GUEST_REGS_RDX] & 0xffffffffULL) << 32) |
		  (context->g_regs[GUEST_REGS_RAX] & 0xffffffffULL);

	if (!vmx_guest_xcr0_mask) {
		vmx_inject_ud(context);
		return VMM_OK;
	}

	/*
	 * x87 state can't be disabled, AVX needs SSE, and only offered
	 * components may be enabled.
	 */
	if (index != 0 || !(val & 0x1) ||
	    (val & ~vmx_guest_xcr0_mask) ||
	    ((val & XSTATE_AVX) && !(val & 0x2))) {
		vmx_inject_gp(context);
		return VMM_OK;
	}

	context->vmx_xcr0 = val;
	xsetbv(0, val);
	vmx_skip_instruction(context);

	return VMM_OK;
}

/*
 * Refresh the cached guest view of CR0/CR4. Only the bits in the
 * guest/host masks trap when written; the guest changes all other bits
 * (e.g. CR4.PAE, CR0.TS) directly in GUEST_CRx without a VM exit. So the
 * guest-visible value is the read shadow for owned bits and the real
 * register for the rest.
 */
static void vmx_sync_guest_crs(struct vcpu_hw_context *context)
{
	u64 mask;

	mask = vmr(CR0_GUEST_HOST_MASK);
	context->vmx_cr0_shadow = (vmr(GUEST_CR0) & ~mask) |
				  (vmr(CR0_READ_SHADOW) & mask);
	context->g_cr0 = context->vmx_cr0_shadow;

	mask = vmr(CR4_GUEST_HOST_MASK);
	context->vmx_cr4_shadow = (vmr(GUEST_CR4) & ~mask) |
				  (vmr(CR4_READ_SHADOW) & mask);
	context->g_cr4 = context->vmx_cr4_shadow;
}

/*
 * Set VMX_EXIT_TRACE to N > 0 to print the first N VM exits. Handy to
 * see what a guest is doing when it goes quiet.
 */
#define VMX_EXIT_TRACE	0

void vmx_vcpu_exit(struct vcpu_hw_context *context)
{
#if VMX_EXIT_TRACE
	static u32 traced;
#endif
	exit_reason_t _exit_reason;
	u64 ins_err = 0;

	if (unlikely(context->instruction_error)) {
		if (__vmread(VM_INSTRUCTION_ERROR, &ins_err) == VMM_OK &&
		    ins_err < array_size(ins_err_str))
			X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
				      "VM entry failed: (%ld:%s)\n",
				      ins_err, ins_err_str[ins_err]);
		goto unhandled_vm_exit;
	}

	_exit_reason.r = vmr(VM_EXIT_REASON);

	if (unlikely(_exit_reason.bits.vm_entry_failure)) {
		switch (_exit_reason.bits.reason) {
		case EXIT_REASON_INVALID_GUEST_STATE:
			X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
				      "VM entry failed: invalid guest state.\n");
			break;
		case EXIT_REASON_MSR_LOADING:
			X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
				      "VM entry failed: MSR loading.\n");
			break;
		case EXIT_REASON_MCE_DURING_VMENTRY:
			X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
				      "VM entry failed: machine-check.\n");
			break;
		default:
			X86_DEBUG_LOG(vtx_intercept, LVL_ERR,
				      "VM entry failed: reason %d.\n",
				      _exit_reason.bits.reason);
			break;
		}
		goto unhandled_vm_exit;
	}

	VMX_GUEST_SAVE_EQ(context);
	VMX_GUEST_SAVE_RIP(context);
	vmx_sync_guest_crs(context);

#if VMX_EXIT_TRACE
	if (traced < VMX_EXIT_TRACE) {
		traced++;
		vmm_printf("exit %d rip 0x%"PRIx64" qual 0x%"PRIx64" rax 0x%"
			   PRIx64" gpa 0x%"PRIx64"\n",
			   _exit_reason.bits.reason, VMX_GUEST_RIP(context),
			   VMX_GUEST_EQ(context),
			   context->g_regs[GUEST_REGS_RAX],
			   vmr(GUEST_PHYSICAL_ADDRESS));
	}
#endif

	/* An event interrupted by this exit must be delivered again */
	vmx_requeue_idt_vectoring_event();

	if (vmx_handle_vmexit(context, _exit_reason.bits.reason) == VMM_OK)
		return;

	vmm_printf("%s: failed to handle VM exit %d at RIP 0x%"PRIx64"\n",
		   context->assoc_vcpu->name, _exit_reason.bits.reason,
		   VMX_GUEST_RIP(context));

 unhandled_vm_exit:
	context->vcpu_emergency_shutdown(context);
}
