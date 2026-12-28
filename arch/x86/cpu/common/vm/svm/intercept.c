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
 * @file intercept.c
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
 * @brief SVM intercept (#VMEXIT) handling code.
 *
 * Every #VMEXIT lands in svm_vcpu_exit(). Like on VMX it is called from
 * the software interrupt that follows the exit (see
 * arch_guest_handle_vm_exit()), so handlers may block the vCPU (HLT)
 * or let the scheduler preempt it.
 *
 * The design rules are the ones of the VMX backend: the guest owns
 * everything the processor lets it own natively (page tables through
 * NPT, control registers, segments, exceptions); port I/O and most
 * MSRs are emulated or behave like absent hardware; and faults that
 * the guest can cause itself are reflected to the guest (#GP/#UD)
 * instead of killing it.
 */
#include <vmm_error.h>
#include <vmm_types.h>
#include <vmm_stdio.h>
#include <vmm_host_aspace.h>
#include <vmm_guest_aspace.h>
#include <vmm_vcpu_irq.h>
#include <vmm_devemu.h>
#include <vmm_manager.h>
#include <libs/stringlib.h>
#include <processor_flags.h>
#include <processor.h>
#include <cpu_vm.h>
#include <cpu_msr.h>
#include <cpu_features.h>
#include <arch_guest_helper.h>
#include <vm/svm.h>
#include <vm/svm_intercept.h>
#include <vm/emulate.h>
#include <x86_debug_log.h>

DEFINE_X86_DEBUG_LOG_SUBSYS_LEVEL(svm_intercept, X86_DEBUG_LOG_LVL_INFO);

/* Exception vectors used for injection */
#define X86_VEC_BP		3
#define X86_VEC_OF		4
#define X86_VEC_UD		6
#define X86_VEC_GP		13

/* EXITINTINFO / EVENTINJ event types */
#define SVM_EVTYPE_SOFT_INT	4

/* IOIO intercept: EXITINFO1 bits */
#define IOIO_TYPE_IN		(1ULL << 0)
#define IOIO_STR		(1ULL << 2)
#define IOIO_REP		(1ULL << 3)
#define IOIO_SZ_SHIFT		4	/* bits 6:4 = 32, 16, 8 bit access */
#define IOIO_ADDR_SHIFT		7	/* bits 9:7 = 64, 32, 16 bit address */
#define IOIO_SEG_SHIFT		10	/* bits 12:10 = segment (ES..GS) */
#define IOIO_PORT_SHIFT		16

/* NPF: EXITINFO1 error code bits */
#define NPF_PRESENT		(1ULL << 0)

/*
 * Opcode length (without prefixes) of the intercepted instructions.
 * Only needed when the processor doesn't provide the next RIP.
 */
#define LEN_CPUID		2	/* 0f a2 */
#define LEN_MSR			2	/* 0f 32 / 0f 30 */
#define LEN_HLT			1	/* f4 */
#define LEN_INVD		2	/* 0f 08 */
#define LEN_XSETBV		3	/* 0f 01 d1 */

/*
 * ---------------------------------------------------------------------
 * Small helpers
 * ---------------------------------------------------------------------
 */
static inline bool svm_guest_long_mode(struct vmcb *vmcb)
{
	return (vmcb->efer & EFER_LMA) && vmcb->cs.attrs.fields.l;
}

/*
 * Retire the instruction that caused the intercept. With next RIP
 * save the processor tells us where the next instruction starts;
 * without it we skip the prefixes and add the opcode length. Executing
 * an instruction also ends an STI / MOV SS interrupt shadow.
 */
static void svm_skip_instruction(struct vcpu_hw_context *context,
				 u32 opcode_len)
{
	struct vmcb *vmcb = context->vmcb;
	u64 lin;
	u32 i;
	u8 b;

	if (svm_has_nrips && vmcb->nextrip) {
		vmcb->rip = vmcb->nextrip;
	} else {
		lin = vmcb->cs.base + vmcb->rip;
		if (!svm_guest_long_mode(vmcb))
			lin &= 0xffffffffULL;

		for (i = 0; i < 14; i++) {
			if (x86_read_guest_linear(context, lin + i, &b, 1))
				break;
			if (b == 0x66 || b == 0x67 || b == 0xf0 ||
			    b == 0xf2 || b == 0xf3 || b == 0x26 ||
			    b == 0x2e || b == 0x36 || b == 0x3e ||
			    b == 0x64 || b == 0x65)
				continue;
			if (svm_guest_long_mode(vmcb) && (b & 0xf0) == 0x40)
				continue;	/* REX */
			break;
		}
		vmcb->rip += i + opcode_len;
	}

	if (!svm_guest_long_mode(vmcb))
		vmcb->rip &= 0xffffffffULL;

	vmcb->interrupt_shadow &= ~0x1ULL;
}

/**
 * svm_inject_exception - queue a hardware exception for the next VMRUN
 *
 * In real mode exceptions never push an error code, so it is dropped.
 */
static void svm_inject_exception(struct vcpu_hw_context *context,
				 u32 vector, bool has_err, u32 err)
{
	struct vmcb *vmcb = context->vmcb;

	if (!(vmcb->cr0 & X86_CR0_PE))
		has_err = FALSE;

	vmcb->eventinj.bytes = 0;
	vmcb->eventinj.fields.vector = vector;
	vmcb->eventinj.fields.type = EVENT_TYPE_EXCEPTION;
	vmcb->eventinj.fields.ev = has_err ? 1 : 0;
	vmcb->eventinj.fields.errorcode = has_err ? err : 0;
	vmcb->eventinj.fields.v = 1;
}

static inline void svm_inject_gp(struct vcpu_hw_context *context)
{
	svm_inject_exception(context, X86_VEC_GP, TRUE, 0);
}

static inline void svm_inject_ud(struct vcpu_hw_context *context)
{
	svm_inject_exception(context, X86_VEC_UD, FALSE, 0);
}

/*
 * If the #VMEXIT happened while the processor was delivering an event
 * through the guest IDT (e.g. the IDT or the handler's stack caused a
 * nested page fault), the event was not delivered and must be injected
 * again when we resume the guest. This matters a lot to us since guest
 * memory is mapped lazily on first touch.
 *
 * Software interrupts (INT n) and the INT3/INTO traps are not injected
 * again: the guest RIP still points to the instruction, which simply
 * executes once more.
 */
static void svm_requeue_exit_event(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;
	eventinj_t ev = vmcb->exitintinfo;

	if (!ev.fields.v)
		return;

	if (ev.fields.type == SVM_EVTYPE_SOFT_INT)
		return;

	if (ev.fields.type == EVENT_TYPE_EXCEPTION &&
	    (ev.fields.vector == X86_VEC_BP || ev.fields.vector == X86_VEC_OF))
		return;

	vmcb->eventinj = ev;
}

/*
 * ---------------------------------------------------------------------
 * CPUID
 * ---------------------------------------------------------------------
 */
static int svm_handle_cpuid(struct vcpu_hw_context *context)
{
	u32 a, b, c, d;

	x86_guest_cpuid((u32)context->g_regs[GUEST_REGS_RAX],
			(u32)context->g_regs[GUEST_REGS_RCX],
			context->vmcb->cr4, &a, &b, &c, &d);

	context->g_regs[GUEST_REGS_RAX] = a;
	context->g_regs[GUEST_REGS_RBX] = b;
	context->g_regs[GUEST_REGS_RCX] = c;
	context->g_regs[GUEST_REGS_RDX] = d;

	svm_skip_instruction(context, LEN_CPUID);

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * MSRs
 * ---------------------------------------------------------------------
 *
 * Everything reaching here was intercepted by the MSR permission map.
 * MSRs switched by VMLOAD/VMSAVE are passed through and don't exit;
 * they are still handled here for completeness. Unknown MSRs raise #GP
 * like on a CPU which doesn't implement them. Linux accesses optional
 * MSRs with rdmsr_safe() and handles the fault gracefully.
 */
#define MSR_MTRR_FIRST			0x00000200
#define MSR_MTRR_LAST			0x000002ff
#define MSR_IA32_BIOS_UPDT_TRIG		0x00000079
#define MSR_AMD64_DE_CFG		0xc0011029
#define MSR_K8_INT_PENDING_MSG		0xc0010055
#define MSR_VM_CR			0xc0010114
#define VM_CR_SVMDIS			(1ULL << 4)

/* EFER bits the guest may set */
#define SVM_GUEST_EFER_MASK	(EFER_SCE | EFER_LME | EFER_LMA | EFER_NX)

/* Report each unhandled MSR only a limited number of times */
static u32 svm_unknown_msr_logs;

static int svm_handle_rdmsr(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;
	u32 msr = (u32)context->g_regs[GUEST_REGS_RCX];
	u64 val = 0;

	switch (msr) {
	case MSR_EFER:
		/* SVME is ours */
		val = vmcb->efer & ~(u64)EFER_SVME;
		break;
	case MSR_FS_BASE:
		val = vmcb->fs.base;
		break;
	case MSR_GS_BASE:
		val = vmcb->gs.base;
		break;
	case MSR_SHADOW_GS_BASE:
		val = vmcb->kerngsbase;
		break;
	case MSR_STAR:
		val = vmcb->star;
		break;
	case MSR_LSTAR:
		val = vmcb->lstar;
		break;
	case MSR_CSTAR:
		val = vmcb->cstar;
		break;
	case MSR_SYSCALL_MASK:
		val = vmcb->sfmask;
		break;
	case MSR_IA32_SYSENTER_CS:
		val = vmcb->sysenter_cs;
		break;
	case MSR_IA32_SYSENTER_ESP:
		val = vmcb->sysenter_esp;
		break;
	case MSR_IA32_SYSENTER_EIP:
		val = vmcb->sysenter_eip;
		break;
	case MSR_IA32_CR_PAT:
		val = vmcb->g_pat;
		break;
	case MSR_IA32_TSC:
		rdtscll(val);
		val += vmcb->tsc_offset;
		break;
	case MSR_IA32_APICBASE:
		/* Default base, bootstrap processor, APIC globally off */
		val = 0xfee00000ULL | (1ULL << 8);
		break;
	case MSR_VM_CR:
		/* SVM isn't offered to the guest */
		val = VM_CR_SVMDIS;
		break;
	case MSR_IA32_PLATFORM_ID:
	case MSR_IA32_UCODE_REV:
	case MSR_MTRRcap:
	case MSR_IA32_MCG_CAP:
	case MSR_IA32_MCG_STATUS:
	case MSR_K7_HWCR:
	case MSR_K8_SYSCFG:
	case MSR_AMD64_DE_CFG:
	case MSR_K8_INT_PENDING_MSG:	/* no C1E: "AMD E400" idle check */
		val = 0;
		break;
	default:
		if (msr >= MSR_MTRR_FIRST && msr <= MSR_MTRR_LAST) {
			val = 0;
			break;
		}
		if (svm_unknown_msr_logs++ < 32)
			vmm_printf("%s: RDMSR 0x%x not emulated, #GP\n",
				   context->assoc_vcpu->name, msr);
		svm_inject_gp(context);
		return VMM_OK;
	}

	context->g_regs[GUEST_REGS_RAX] = (u32)val;
	context->g_regs[GUEST_REGS_RDX] = (u32)(val >> 32);
	svm_skip_instruction(context, LEN_MSR);

	return VMM_OK;
}

static int svm_handle_wrmsr(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;
	u32 msr = (u32)context->g_regs[GUEST_REGS_RCX];
	u64 val = ((context->g_regs[GUEST_REGS_RDX] & 0xffffffffULL) << 32)
		| (context->g_regs[GUEST_REGS_RAX] & 0xffffffffULL);

	switch (msr) {
	case MSR_EFER:
		if (val & ~(u64)SVM_GUEST_EFER_MASK) {
			svm_inject_gp(context);
			return VMM_OK;
		}
		/* LME can't change while paging is on */
		if ((vmcb->cr0 & X86_CR0_PG) &&
		    ((val ^ vmcb->efer) & EFER_LME)) {
			svm_inject_gp(context);
			return VMM_OK;
		}
		/*
		 * LMA is read only: the processor sets it when the guest
		 * turns paging on with LME set.
		 */
		val &= ~(u64)EFER_LMA;
		val |= vmcb->efer & EFER_LMA;
		vmcb->efer = val | EFER_SVME;
		context->g_efer = val;
		break;
	case MSR_FS_BASE:
		vmcb->fs.base = val;
		break;
	case MSR_GS_BASE:
		vmcb->gs.base = val;
		break;
	case MSR_SHADOW_GS_BASE:
		vmcb->kerngsbase = val;
		break;
	case MSR_STAR:
		vmcb->star = val;
		break;
	case MSR_LSTAR:
		vmcb->lstar = val;
		break;
	case MSR_CSTAR:
		vmcb->cstar = val;
		break;
	case MSR_SYSCALL_MASK:
		vmcb->sfmask = val;
		break;
	case MSR_IA32_SYSENTER_CS:
		vmcb->sysenter_cs = val;
		break;
	case MSR_IA32_SYSENTER_ESP:
		vmcb->sysenter_esp = val;
		break;
	case MSR_IA32_SYSENTER_EIP:
		vmcb->sysenter_eip = val;
		break;
	case MSR_IA32_CR_PAT:
		vmcb->g_pat = val;
		break;
	case MSR_IA32_TSC:
	case MSR_IA32_APICBASE:
	case MSR_IA32_UCODE_REV:
	case MSR_IA32_BIOS_UPDT_TRIG:
	case MSR_IA32_MCG_STATUS:
	case MSR_K7_HWCR:
	case MSR_AMD64_DE_CFG:
	case MSR_K8_INT_PENDING_MSG:
		/* Accepted and ignored */
		break;
	default:
		if (msr >= MSR_MTRR_FIRST && msr <= MSR_MTRR_LAST)
			break;
		if (svm_unknown_msr_logs++ < 32)
			vmm_printf("%s: WRMSR 0x%x <- 0x%"PRIx64" not "
				   "emulated, #GP\n",
				   context->assoc_vcpu->name, msr, val);
		svm_inject_gp(context);
		return VMM_OK;
	}

	svm_skip_instruction(context, LEN_MSR);

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * Port I/O
 * ---------------------------------------------------------------------
 */

/* Segment register by the number in the IOIO EXITINFO1 */
static struct seg_selector *svm_seg(struct vmcb *vmcb, u32 seg)
{
	switch (seg) {
	case 0: return &vmcb->es;
	case 1: return &vmcb->cs;
	case 2: return &vmcb->ss;
	case 4: return &vmcb->fs;
	case 5: return &vmcb->gs;
	default: return &vmcb->ds;
	}
}

static int svm_handle_ioio(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;
	u64 info = vmcb->exitinfo1;
	u32 port = (u32)(info >> IOIO_PORT_SHIFT) & 0xffff;
	bool in = !!(info & IOIO_TYPE_IN);
	u32 size, val;
	u64 rax, addr_mask, lin;
	struct seg_selector *seg;

	switch ((info >> IOIO_SZ_SHIFT) & 0x7) {
	case 1:
		size = 1;
		break;
	case 2:
		size = 2;
		break;
	default:
		size = 4;
		break;
	}

	if (info & IOIO_STR) {
		switch ((info >> IOIO_ADDR_SHIFT) & 0x7) {
		case 1:
			addr_mask = 0xffffULL;
			break;
		case 2:
			addr_mask = 0xffffffffULL;
			break;
		default:
			addr_mask = ~0ULL;
			break;
		}

		/*
		 * INS writes to ES:rDI (no override possible), OUTS reads
		 * from DS:rSI or the segment given by a prefix.
		 */
		if (in) {
			seg = &vmcb->es;
			lin = context->g_regs[GUEST_REGS_RDI];
		} else {
			seg = svm_seg(vmcb, (info >> IOIO_SEG_SHIFT) & 0x7);
			lin = context->g_regs[GUEST_REGS_RSI];
		}
		lin = seg->base + (lin & addr_mask);
		if (!svm_guest_long_mode(vmcb))
			lin &= 0xffffffffULL;

		if (x86_guest_string_io(context, port, size, in,
					!!(info & IOIO_REP), lin,
					addr_mask) != VMM_OK) {
			svm_inject_gp(context);
			return VMM_OK;
		}
	} else if (in) {
		/* IN: AL/AX are merged, EAX zero extends into RAX */
		rax = context->g_regs[GUEST_REGS_RAX];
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
		val = (u32)context->g_regs[GUEST_REGS_RAX];
		if (size == 1)
			val &= 0xff;
		else if (size == 2)
			val &= 0xffff;
		x86_guest_port_write(context, port, size, val);
	}

	/* EXITINFO2 always holds the RIP of the next instruction */
	vmcb->rip = vmcb->exitinfo2;
	vmcb->interrupt_shadow &= ~0x1ULL;

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * Nested page faults: lazy guest memory mapping and MMIO
 * ---------------------------------------------------------------------
 */

/* NOTE: VMM_PAGE_MASK is the in-page offset mask (0xfff) */
#define SVM_PAGE_BASE(addr)	((addr) & ~((physical_addr_t)VMM_PAGE_SIZE - 1))

/*
 * Try to back the 2MB aligned guest physical block around @gpa with
 * one 2MB NPT page. This only works when the whole block belongs to
 * one RAM/ROM region and the host backing is 2MB aligned as well.
 */
static int svm_try_map_2m(struct vcpu_hw_context *context,
			  physical_addr_t gpa)
{
	struct vmm_guest *guest = x86_vcpu_hw_context_guest(context);
	physical_addr_t g2 = gpa & ~(SZ_2M - 1), h2, h;
	physical_size_t avail;
	u32 flags;

	if (vmm_guest_physical_map(guest, g2, SZ_2M, &h2, &avail, &flags))
		return VMM_ENOTAVAIL;

	if (avail < SZ_2M || (h2 & (SZ_2M - 1)) ||
	    !(flags & VMM_REGION_REAL) || !(flags & VMM_REGION_MEMORY))
		return VMM_ENOTAVAIL;

	/* Lazily mapped regions may still be split between two banks */
	if (vmm_guest_physical_map(guest, g2 + SZ_2M - VMM_PAGE_SIZE,
				   VMM_PAGE_SIZE, &h, &avail, &flags) ||
	    h != h2 + SZ_2M - VMM_PAGE_SIZE)
		return VMM_ENOTAVAIL;

	return npt_create_map(context, g2, h2, SZ_2M);
}

static int svm_handle_npf(struct vcpu_hw_context *context)
{
	struct vmm_guest *guest = x86_vcpu_hw_context_guest(context);
	struct vmcb *vmcb = context->vmcb;
	physical_addr_t gpa = vmcb->exitinfo2;
	physical_addr_t hpa;
	physical_size_t avail;
	u32 flags;
	int rc;

	/*
	 * Everything we map is mapped with full rights, so a fault on a
	 * present page means the table is broken.
	 */
	if (vmcb->exitinfo1 & NPF_PRESENT) {
		X86_DEBUG_LOG(svm_intercept, LVL_ERR,
			      "NPF on present GPA 0x%"PRIPADDR" error 0x%"
			      PRIx64"\n", gpa, vmcb->exitinfo1);
		return VMM_EFAIL;
	}

	rc = vmm_guest_physical_map(guest, SVM_PAGE_BASE(gpa), VMM_PAGE_SIZE,
				    &hpa, &avail, &flags);

	if (rc == VMM_OK && (flags & VMM_REGION_REAL) &&
	    (flags & VMM_REGION_MEMORY)) {
		/*
		 * Guest RAM or ROM (BIOS images are RAM backed and also
		 * writable, the chipset shadow RAM emulation relies on it).
		 * Map it and let the guest retry the access.
		 */
		if (svm_try_map_2m(context, gpa) == VMM_OK)
			return VMM_OK;

		rc = npt_create_map(context, SVM_PAGE_BASE(gpa),
				    SVM_PAGE_BASE(hpa), VMM_PAGE_SIZE);
		if (rc != VMM_OK)
			X86_DEBUG_LOG(svm_intercept, LVL_ERR,
				      "NPT map of GPA 0x%"PRIPADDR" -> HPA 0x%"
				      PRIPADDR" failed (%d)\n", gpa, hpa, rc);
		return rc;
	}

	/*
	 * Emulated device memory, or nothing at all at this address. Both
	 * go through the instruction emulator; absent memory reads as
	 * all ones and ignores writes.
	 */
	rc = x86_emulate_mmio(context, gpa);
	if (rc != VMM_OK) {
		X86_DEBUG_LOG(svm_intercept, LVL_ERR,
			      "MMIO emulation failed at GPA 0x%"PRIPADDR
			      " error 0x%"PRIx64"\n", gpa, vmcb->exitinfo1);
	} else {
		vmcb->interrupt_shadow &= ~0x1ULL;
	}

	return rc;
}

/*
 * ---------------------------------------------------------------------
 * HLT
 * ---------------------------------------------------------------------
 */
static int svm_handle_hlt(struct vcpu_hw_context *context)
{
	struct vmm_vcpu *vcpu = context->assoc_vcpu;

	svm_skip_instruction(context, LEN_HLT);

	if (!(context->vmcb->rflags & X86_EFLAGS_IF)) {
		/*
		 * Halted with interrupts disabled: only NMI/INIT/reset can
		 * wake the processor. Guests do this to stop for good
		 * (panic, power off without ACPI). We emulate none of
		 * those wake-ups, so halt the guest like a powered-off
		 * machine.
		 */
		vmm_printf("%s: %s stopped (halted with interrupts disabled)\n",
			   vcpu->name, vcpu->guest->name);
		vmm_manager_guest_halt(vcpu->guest);
		return VMM_OK;
	}

	/*
	 * Give up the CPU until an interrupt shows up. Interrupts are
	 * injected on the way back into the guest (see svm.c).
	 */
	if (!arch_guest_intr_pending(vcpu->guest))
		vmm_vcpu_irq_wait_timeout(vcpu, 0);

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * XSETBV
 * ---------------------------------------------------------------------
 */
static int svm_handle_xsetbv(struct vcpu_hw_context *context)
{
	u32 index = (u32)context->g_regs[GUEST_REGS_RCX];
	u64 val = ((context->g_regs[GUEST_REGS_RDX] & 0xffffffffULL) << 32) |
		  (context->g_regs[GUEST_REGS_RAX] & 0xffffffffULL);

	switch (x86_guest_xsetbv(context, index, val)) {
	case VMM_OK:
		svm_skip_instruction(context, LEN_XSETBV);
		break;
	case VMM_ENOTSUPP:
		svm_inject_ud(context);
		break;
	default:
		svm_inject_gp(context);
		break;
	}

	return VMM_OK;
}

/*
 * ---------------------------------------------------------------------
 * Exit dispatcher
 * ---------------------------------------------------------------------
 */
static int svm_handle_vmexit(struct vcpu_hw_context *context, u64 exitcode)
{
	switch (exitcode) {
	case VMEXIT_INTR:
		/*
		 * Host interrupt. It was taken by the host when interrupts
		 * were enabled again after the #VMEXIT.
		 */
		return VMM_OK;

	case VMEXIT_NMI:
		/* Host NMI that arrived while the guest was running */
		asm volatile("int $2");
		return VMM_OK;

	case VMEXIT_VINTR:
		/*
		 * Interrupt window opened. The interrupt itself is injected
		 * by the entry path, nothing to do here.
		 */
		return VMM_OK;

	case VMEXIT_SHUTDOWN:
		vmm_printf("%s: triple fault\n", context->assoc_vcpu->name);
		return VMM_EFAIL;

	case VMEXIT_CPUID:
		return svm_handle_cpuid(context);

	case VMEXIT_HLT:
		return svm_handle_hlt(context);

	case VMEXIT_INVD:
		/* Nothing to emulate: caches are coherent, just retire */
		svm_skip_instruction(context, LEN_INVD);
		return VMM_OK;

	case VMEXIT_VMRUN:
	case VMEXIT_VMMCALL:
	case VMEXIT_VMLOAD:
	case VMEXIT_VMSAVE:
	case VMEXIT_STGI:
	case VMEXIT_CLGI:
	case VMEXIT_SKINIT:
	case VMEXIT_INVLPGA:
	case VMEXIT_MONITOR:
	case VMEXIT_MWAIT:
	case VMEXIT_MWAIT_CONDITIONAL:
		/* Not offered to the guest through CPUID */
		svm_inject_ud(context);
		return VMM_OK;

	case VMEXIT_XSETBV:
		return svm_handle_xsetbv(context);

	case VMEXIT_IOIO:
		return svm_handle_ioio(context);

	case VMEXIT_MSR:
		if (context->vmcb->exitinfo1)
			return svm_handle_wrmsr(context);
		return svm_handle_rdmsr(context);

	case VMEXIT_NPF:
		return svm_handle_npf(context);

	default:
		X86_DEBUG_LOG(svm_intercept, LVL_ERR,
			      "Unhandled #VMEXIT code 0x%"PRIx64"\n", exitcode);
		return VMM_EFAIL;
	}
}

/*
 * Set SVM_EXIT_TRACE to N > 0 to print the first N exits. Handy to see
 * what a guest is doing when it goes quiet.
 */
#define SVM_EXIT_TRACE	0

void svm_vcpu_exit(struct vcpu_hw_context *context)
{
#if SVM_EXIT_TRACE
	static u32 traced;
#endif
	struct vmcb *vmcb = context->vmcb;
	u64 exitcode = vmcb->exitcode;

	/* The injected event (if any) was delivered or is in EXITINTINFO */
	vmcb->eventinj.bytes = 0;

	if (unlikely(exitcode == (u64)VMEXIT_INVALID)) {
		vmm_printf("%s: VMRUN failed: invalid guest state\n",
			   context->assoc_vcpu->name);
		goto unhandled_vm_exit;
	}

	context->g_cr0 = vmcb->cr0;
	context->g_cr3 = vmcb->cr3;
	context->g_cr4 = vmcb->cr4;

#if SVM_EXIT_TRACE
	if (traced < SVM_EXIT_TRACE) {
		traced++;
		vmm_printf("exit 0x%"PRIx64" rip 0x%"PRIx64" info1 0x%"PRIx64
			   " info2 0x%"PRIx64" rax 0x%"PRIx64"\n", exitcode,
			   vmcb->rip, vmcb->exitinfo1, vmcb->exitinfo2,
			   context->g_regs[GUEST_REGS_RAX]);
	}
#endif

	/* An event interrupted by this exit must be delivered again */
	svm_requeue_exit_event(context);

	if (svm_handle_vmexit(context, exitcode) == VMM_OK)
		return;

	vmm_printf("%s: failed to handle #VMEXIT 0x%"PRIx64" at RIP 0x%"
		   PRIx64"\n", context->assoc_vcpu->name, exitcode, vmcb->rip);

 unhandled_vm_exit:
	context->vcpu_emergency_shutdown(context);
}

void svm_dump_guest_state(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;

	vmm_printf("RAX: 0x%"PRIx64" RBX: 0x%"PRIx64
		   " RCX: 0x%"PRIx64" RDX: 0x%"PRIx64"\n",
		   context->g_regs[GUEST_REGS_RAX],
		   context->g_regs[GUEST_REGS_RBX],
		   context->g_regs[GUEST_REGS_RCX],
		   context->g_regs[GUEST_REGS_RDX]);
	vmm_printf("R08: 0x%"PRIx64" R09: 0x%"PRIx64
		   " R10: 0x%"PRIx64" R11: 0x%"PRIx64"\n",
		   context->g_regs[GUEST_REGS_R8], context->g_regs[GUEST_REGS_R9],
		   context->g_regs[GUEST_REGS_R10],
		   context->g_regs[GUEST_REGS_R11]);
	vmm_printf("R12: 0x%"PRIx64" R13: 0x%"PRIx64
		   " R14: 0x%"PRIx64" R15: 0x%"PRIx64"\n",
		   context->g_regs[GUEST_REGS_R12],
		   context->g_regs[GUEST_REGS_R13],
		   context->g_regs[GUEST_REGS_R14],
		   context->g_regs[GUEST_REGS_R15]);
	vmm_printf("RSP: 0x%"PRIx64" RBP: 0x%"PRIx64
		   " RDI: 0x%"PRIx64" RSI: 0x%"PRIx64"\n",
		   vmcb->rsp, context->g_regs[GUEST_REGS_RBP],
		   context->g_regs[GUEST_REGS_RDI],
		   context->g_regs[GUEST_REGS_RSI]);
	vmm_printf("RIP: 0x%"PRIx64" RFLAGS: 0x%"PRIx64" CPL: %d\n",
		   vmcb->rip, vmcb->rflags, vmcb->cpl);
	vmm_printf("CR0: 0x%"PRIx64" CR2: 0x%"PRIx64
		   " CR3: 0x%"PRIx64" CR4: 0x%"PRIx64" EFER: 0x%"PRIx64"\n",
		   vmcb->cr0, vmcb->cr2, vmcb->cr3, vmcb->cr4, vmcb->efer);
	vmm_printf("EXITCODE: 0x%"PRIx64" INFO1: 0x%"PRIx64
		   " INFO2: 0x%"PRIx64" EXITINTINFO: 0x%"PRIx64"\n",
		   vmcb->exitcode, vmcb->exitinfo1, vmcb->exitinfo2,
		   vmcb->exitintinfo.bytes);

	dump_seg_selector("CS ", &vmcb->cs);
	dump_seg_selector("DS ", &vmcb->ds);
	dump_seg_selector("ES ", &vmcb->es);
	dump_seg_selector("SS ", &vmcb->ss);
	dump_seg_selector("FS ", &vmcb->fs);
	dump_seg_selector("GS ", &vmcb->gs);
	dump_seg_selector("GDT", &vmcb->gdtr);
	dump_seg_selector("LDT", &vmcb->ldtr);
	dump_seg_selector("IDT", &vmcb->idtr);
	dump_seg_selector("TR ", &vmcb->tr);
}
