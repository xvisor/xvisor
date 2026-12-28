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
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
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
#include <vm/emulate.h>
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
 * CPUID: what the guest sees is worked out in vm/guest_cpu.c
 */
static void vmx_handle_cpuid(struct vcpu_hw_context *context)
{
	u32 a, b, c, d;

	x86_guest_cpuid((u32)context->g_regs[GUEST_REGS_RAX],
			(u32)context->g_regs[GUEST_REGS_RCX],
			context->vmx_cr4_shadow, &a, &b, &c, &d);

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
		val = x86_get_gpr(context, reg);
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
			x86_set_gpr(context, reg, vmr(GUEST_CR3));
			break;
		case 8:
			x86_set_gpr(context, reg, context->g_cr8);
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
	u64 addr_mask;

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

	if (x86_guest_string_io(context, port, size, in, rep, lin,
				addr_mask) != VMM_OK) {
		vmx_inject_gp(context);
		return VMM_OK;
	}

	vmx_skip_instruction(context);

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
		val = x86_guest_port_read(context, port, size);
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
		x86_guest_port_write(context, port, size, val);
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
	rc = x86_emulate_mmio(context, gpa);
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
 * XSETBV: the value is checked and loaded by the shared code. The
 * hardware already checked CPL and CR4.OSXSAVE (those faults have
 * priority over the VM exit).
 */
static int vmx_handle_xsetbv(struct vcpu_hw_context *context)
{
	u32 index = (u32)context->g_regs[GUEST_REGS_RCX];
	u64 val = ((context->g_regs[GUEST_REGS_RDX] & 0xffffffffULL) << 32) |
		  (context->g_regs[GUEST_REGS_RAX] & 0xffffffffULL);

	switch (x86_guest_xsetbv(context, index, val)) {
	case VMM_OK:
		vmx_skip_instruction(context);
		break;
	case VMM_ENOTSUPP:
		vmx_inject_ud(context);
		break;
	default:
		vmx_inject_gp(context);
		break;
	}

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
