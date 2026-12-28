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
 * @file svm.c
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
 * @brief AMD SVM setup and guest entry.
 *
 * The guest runs unmodified PC firmware from the reset vector, like on
 * Intel VMX: nested paging (NPT) maps guest RAM, every port and most
 * MSRs are intercepted, and interrupts are fetched from the emulated
 * interrupt controller right before each VMRUN.
 */

#include <vmm_host_aspace.h>
#include <vmm_guest_aspace.h>
#include <processor_flags.h>
#include <libs/bitops.h>
#include <libs/stringlib.h>
#include <vmm_error.h>
#include <vmm_stdio.h>
#include <vmm_manager.h>
#include <cpu_features.h>
#include <cpu_msr.h>
#include <cpu_vm.h>
#include <cpu_interrupts.h>
#include <arch_cpu_irq.h>
#include <vm/svm.h>
#include <vm/svm_intercept.h>
#include <vm/emulate.h>
#include <arch_guest_helper.h>
#include <x86_debug_log.h>

DEFINE_X86_DEBUG_LOG_SUBSYS_LEVEL(svm, X86_DEBUG_LOG_LVL_INFO);

/* CPUID 8000_000Ah EDX: SVM features */
#define SVM_FEATURE_NPT			(1 <<  0)
#define SVM_FEATURE_NRIP		(1 <<  3)

/* VM_CR MSR: SVM disabled by firmware */
#define MSR_VM_CR			0xc0010114
#define VM_CR_SVMDIS			(1ULL << 4)

/* Processor supports the next RIP field of the VMCB */
bool svm_has_nrips;

/*
 * Host state areas (UP host). VMRUN saves part of the host state in
 * the host save area (VM_HSAVE_PA MSR). The rest (FS, GS, TR and LDTR
 * hidden state, KernelGSbase, the SYSCALL and SYSENTER MSRs) is shared
 * with the guest through VMLOAD/VMSAVE; we keep the host copy in a
 * second page.
 */
static virtual_addr_t host_save_area;
static virtual_addr_t host_vmsave_area;
static physical_addr_t host_vmsave_pa;

extern void svm_vcpu_exit(struct vcpu_hw_context *context);

static virtual_addr_t alloc_zeroed_page(physical_addr_t *pa)
{
	virtual_addr_t va = vmm_host_alloc_pages(1, VMM_MEMORY_FLAGS_NORMAL);

	if (!va)
		return 0;

	memset((void *)va, 0, VMM_PAGE_SIZE);

	if (pa && vmm_host_va2pa(va, pa) != VMM_OK) {
		vmm_host_free_pages(va, 1);
		return 0;
	}

	return va;
}

/*
 * ---------------------------------------------------------------------
 * MSR permission map
 * ---------------------------------------------------------------------
 *
 * Two bits per MSR (read, write) in three 2KB blocks for the MSR ranges
 * 0000_0000h, C000_0000h and C001_0000h (8K MSRs each).
 */
static void svm_msr_passthrough(struct vcpu_hw_context *context, u32 msr)
{
	u8 *map = (u8 *)context->icept_table.msr_table_virt;
	u32 base, bit;

	if (msr < 0x2000)
		base = 0;
	else if (msr >= 0xc0000000 && msr < 0xc0002000)
		base = 0x800;
	else if (msr >= 0xc0010000 && msr < 0xc0012000)
		base = 0x1000;
	else
		return;

	bit = (msr & 0x1fff) * 2;
	map[base + bit / 8] &= ~(0x3 << (bit % 8));
}

static void svm_setup_msrpm(struct vcpu_hw_context *context)
{
	/* Intercept everything ... */
	memset((void *)context->icept_table.msr_table_virt, 0xff,
	       MSR_INTCPT_TBL_SZ);

	/*
	 * ... except the MSRs that VMLOAD/VMSAVE switch between host and
	 * guest. Their guest values live in the VMCB.
	 */
	svm_msr_passthrough(context, MSR_FS_BASE);
	svm_msr_passthrough(context, MSR_GS_BASE);
	svm_msr_passthrough(context, MSR_SHADOW_GS_BASE);
	svm_msr_passthrough(context, MSR_STAR);
	svm_msr_passthrough(context, MSR_LSTAR);
	svm_msr_passthrough(context, MSR_CSTAR);
	svm_msr_passthrough(context, MSR_SYSCALL_MASK);
	svm_msr_passthrough(context, MSR_IA32_SYSENTER_CS);
	svm_msr_passthrough(context, MSR_IA32_SYSENTER_ESP);
	svm_msr_passthrough(context, MSR_IA32_SYSENTER_EIP);

	context->vmcb->msrpm_base_pa = context->icept_table.msr_table_phys;
}

/*
 * ---------------------------------------------------------------------
 * VMCB setup
 * ---------------------------------------------------------------------
 */
static int svm_set_control_params(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;
	physical_addr_t ncr3;
	int rc;

	/* Nested paging, starting with an empty table */
	rc = npt_init(context, &ncr3);
	if (rc != VMM_OK)
		return rc;

	vmcb->np_enable = 1;
	vmcb->n_cr3 = ncr3;
	vmcb->guest_asid = context->assoc_vcpu->id + 1; /* 0 is the host */
	vmcb->tlb_control = 1;	/* flush on the first VMRUN */
	vmcb->tsc_offset = 0;

	/*
	 * Virtual interrupt masking: the guest's RFLAGS.IF only masks
	 * virtual interrupts. Physical interrupts always cause a VM exit
	 * (INTR intercept) and are taken by the host.
	 */
	vmcb->vintr.fields.intr_masking = 1;

	/*
	 * The guest owns its control registers, segments, page tables and
	 * exceptions. We intercept what touches real hardware, what the
	 * hypervisor needs to see (interrupt window, HLT), and the SVM
	 * instructions which work in the guest because EFER.SVME has to
	 * stay set while it runs. VMRUN intercept is architecturally
	 * required.
	 */
	vmcb->cr_intercepts = 0;
	vmcb->dr_intercepts = 0;
	vmcb->exception_intercepts = 0;
	vmcb->general1_intercepts = (INTRCPT_INTR	|
				     INTRCPT_NMI	|
				     INTRCPT_VINTR	|
				     INTRCPT_CPUID	|
				     INTRCPT_INVD	|
				     INTRCPT_HLT	|
				     INTRCPT_INVLPGA	|
				     INTRCPT_IOIO_PROT	|
				     INTRCPT_MSR_PROT	|
				     INTRCPT_SHUTDOWN);
	vmcb->general2_intercepts = (INTRCPT_VMRUN	|
				     INTRCPT_VMMCALL	|
				     INTRCPT_VMLOAD	|
				     INTRCPT_VMSAVE	|
				     INTRCPT_STDI	|
				     INTRCPT_CLGI	|
				     INTRCPT_SKINIT	|
				     INTRCPT_MONITOR	|
				     INTRCPT_MWAIT	|
				     INTRCPT_MWAIT_IFARM |
				     INTRCPT_XSETBV);

	/* Every port: there is no real hardware for the guest to touch */
	memset((void *)context->icept_table.io_table_virt, 0xff,
	       IO_INTCPT_TBL_SZ);
	vmcb->iopm_base_pa = context->icept_table.io_table_phys;

	svm_setup_msrpm(context);

	return VMM_OK;
}

/* Segment attributes in VMCB format (descriptor bits 8-15 and 20-23) */
#define SVM_SEG_CODE16		0x009b	/* P, S, code, exec/read, accessed */
#define SVM_SEG_DATA16		0x0093	/* P, S, data, read/write, accessed */
#define SVM_SEG_LDT		0x0082	/* P, LDT */
#define SVM_SEG_TSS32_BUSY	0x008b	/* P, busy 32-bit TSS */

static void svm_reset_seg(struct seg_selector *seg, u16 sel, u64 base,
			  u16 attrs)
{
	seg->sel = sel;
	seg->base = base;
	seg->limit = 0xffff;
	seg->attrs.bytes = attrs;
}

/*
 * Put the vCPU in the state a processor has after RESET.
 *
 * The first instruction is fetched from CS.base + RIP = 0xFFFFFFF0.
 * The guest address space maps the BIOS image both just below 1MiB
 * and as an alias just below 4GiB, exactly like a real chipset.
 */
void svm_set_vm_to_powerup_state(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;
	u32 a, b, c, d;

	/* CR0 = 0x60000010: CD, NW and ET set; protection and paging off */
	vmcb->cr0 = X86_CR0_ET | X86_CR0_CD | X86_CR0_NW;
	vmcb->cr2 = 0;
	vmcb->cr3 = 0;
	vmcb->cr4 = 0;
	/* SVME must be set while the guest runs; the guest never sees it */
	vmcb->efer = EFER_SVME;
	vmcb->dr6 = 0xffff0ff0;
	vmcb->dr7 = 0x400;
	vmcb->rflags = 0x2;	/* bit 1 is reserved and always 1 */
	vmcb->rip = 0xfff0;
	vmcb->rsp = 0;
	vmcb->rax = 0;
	vmcb->cpl = 0;
	vmcb->g_pat = MSR_IA32_CR_PAT_RESET;

	/* CS base 0xFFFF0000 until the first far jump reloads it */
	svm_reset_seg(&vmcb->cs, 0xf000, 0xffff0000ULL, SVM_SEG_CODE16);
	svm_reset_seg(&vmcb->ds, 0, 0, SVM_SEG_DATA16);
	svm_reset_seg(&vmcb->es, 0, 0, SVM_SEG_DATA16);
	svm_reset_seg(&vmcb->fs, 0, 0, SVM_SEG_DATA16);
	svm_reset_seg(&vmcb->gs, 0, 0, SVM_SEG_DATA16);
	svm_reset_seg(&vmcb->ss, 0, 0, SVM_SEG_DATA16);
	svm_reset_seg(&vmcb->ldtr, 0, 0, SVM_SEG_LDT);
	svm_reset_seg(&vmcb->tr, 0, 0, SVM_SEG_TSS32_BUSY);
	svm_reset_seg(&vmcb->gdtr, 0, 0, 0);
	svm_reset_seg(&vmcb->idtr, 0, 0, 0);

	/* SYSCALL/SYSENTER MSRs, loaded into the CPU by VMLOAD */
	vmcb->star = vmcb->lstar = vmcb->cstar = vmcb->sfmask = 0;
	vmcb->kerngsbase = 0;
	vmcb->sysenter_cs = vmcb->sysenter_esp = vmcb->sysenter_eip = 0;

	vmcb->interrupt_shadow = 0;
	vmcb->eventinj.bytes = 0;
	vmcb->vintr.fields.irq = 0;

	/*
	 * EDX holds the processor signature after reset. Firmware uses it
	 * to identify the CPU family/model/stepping.
	 */
	memset(context->g_regs, 0, sizeof(context->g_regs));
	cpuid(1, &a, &b, &c, &d);
	context->g_regs[GUEST_REGS_RDX] = a;

	context->g_xcr0 = XSTATE_X87;	/* reset value: x87 state only */
	context->g_cr0 = vmcb->cr0;
	context->g_cr1 = context->g_cr2 = context->g_cr3 = 0;
	context->g_cr4 = 0;
	context->g_cr8 = 0;
	context->g_efer = 0;
}

/*
 * ---------------------------------------------------------------------
 * Guest state for the shared instruction emulator
 * ---------------------------------------------------------------------
 */
static void svm_get_guest_state(struct vcpu_hw_context *context,
				struct x86_guest_state *st)
{
	struct vmcb *vmcb = context->vmcb;

	st->rip = vmcb->rip;
	st->rsp = vmcb->rsp;
	st->rflags = vmcb->rflags;
	st->cr0 = vmcb->cr0;
	st->cr3 = vmcb->cr3;
	st->cr4 = vmcb->cr4;
	st->efer = vmcb->efer;
	st->cs_base = vmcb->cs.base;
	st->cs_l = vmcb->cs.attrs.fields.l;
	st->cs_db = vmcb->cs.attrs.fields.db;

	/*
	 * Unlike Intel, AMD processors don't keep the PAE PDPTEs in the
	 * guest state: they are read from guest memory as needed.
	 */
	memset(st->pdpte, 0, sizeof(st->pdpte));
	if ((st->cr0 & X86_CR0_PG) && (st->cr4 & X86_CR4_PAE) &&
	    !(st->efer & EFER_LMA))
		vmm_guest_memory_read(context->assoc_vcpu->guest,
				      st->cr3 & 0xffffffe0ULL, st->pdpte,
				      sizeof(st->pdpte), TRUE);
}

static void svm_set_guest_rip(struct vcpu_hw_context *context, u64 rip)
{
	context->vmcb->rip = rip;
}

static void svm_set_guest_rsp(struct vcpu_hw_context *context, u64 rsp)
{
	context->vmcb->rsp = rsp;
}

/*
 * ---------------------------------------------------------------------
 * Guest entry
 * ---------------------------------------------------------------------
 */

/**
 * svm_inject_pending_interrupt - deliver the guest INTR line
 *
 * Called with host interrupts disabled right before VMRUN. If the
 * interrupt controller asserts INTR and the guest can take an interrupt
 * (RFLAGS.IF=1 and no STI/MOV-SS shadow), the interrupt is acknowledged
 * (INTA cycle) and its vector injected. Otherwise a virtual interrupt
 * is requested (V_IRQ): the processor exits on the VINTR intercept as
 * soon as the guest can take it, and we try again.
 *
 * Only one event can be injected per VMRUN. If one is already queued
 * (an exception or a re-injected event) the interrupt waits for the
 * window as well.
 */
static void svm_inject_pending_interrupt(struct vcpu_hw_context *context)
{
	struct vmm_guest *guest = context->assoc_vcpu->guest;
	struct vmcb *vmcb = context->vmcb;
	bool want_window = FALSE;
	int vector;

	if (arch_guest_intr_pending(guest)) {
		if (vmcb->eventinj.fields.v) {
			want_window = TRUE;
		} else if ((vmcb->rflags & X86_EFLAGS_IF) &&
			   !(vmcb->interrupt_shadow & 0x1)) {
			vector = arch_guest_intr_ack(guest);
			if (vector >= 0) {
				vmcb->eventinj.bytes = 0;
				vmcb->eventinj.fields.vector = vector & 0xff;
				vmcb->eventinj.fields.type = EVENT_TYPE_INTR;
				vmcb->eventinj.fields.v = 1;
			}
			/* More interrupts may be lined up behind it */
			want_window = arch_guest_intr_pending(guest);
		} else {
			want_window = TRUE;
		}
	}

	/*
	 * The VINTR intercept is always on, so the guest never takes the
	 * virtual interrupt itself: it only tells us the window is open.
	 */
	vmcb->vintr.fields.irq = want_window ? 1 : 0;
	vmcb->vintr.fields.ign_tpr = 1;
	vmcb->vintr.fields.vector = 0;
}

static void svm_vcpu_run(struct vcpu_hw_context *context)
{
	struct vmcb *vmcb = context->vmcb;
	physical_addr_t host_pa = host_vmsave_pa;

	/*
	 * Interrupts stay disabled from the injection decision until
	 * VMRUN. A host interrupt arriving in between stays pending and
	 * causes an immediate #VMEXIT, so no event is lost or injected
	 * late.
	 */
	arch_cpu_irq_disable();
	x86_guest_load_xcr0(context);
	svm_inject_pending_interrupt(context);

	vmcb->rax = context->g_regs[GUEST_REGS_RAX];

	/*
	 * With GIF clear nothing (not even NMI/SMI) can get between the
	 * host VMSAVE and VMLOAD, while FS/GS/TR hold guest values.
	 *
	 * With virtual interrupt masking, the host RFLAGS.IF saved by
	 * VMRUN decides whether physical interrupts exit the guest, so
	 * enter with IF set. GIF=0 still holds them off until VMRUN.
	 */
	clgi();
	arch_cpu_irq_enable();

	asm volatile("push %%rbp\n\t"
		     "push %%rax\n\t"			/* context */
		     "push %%rdi\n\t"			/* host VMSAVE area */

		     /* Host part of the state VMRUN doesn't save */
		     "mov (%%rsp), %%rax\n\t"
		     "vmsave %%rax\n\t"
		     "mov 8(%%rsp), %%rax\n\t"

		     /* Load guest registers (RAX/RSP/RIP are in the VMCB) */
		     "mov %c[rbx](%%rax), %%rbx\n\t"
		     "mov %c[rcx](%%rax), %%rcx\n\t"
		     "mov %c[rdx](%%rax), %%rdx\n\t"
		     "mov %c[rsi](%%rax), %%rsi\n\t"
		     "mov %c[rdi](%%rax), %%rdi\n\t"
		     "mov %c[rbp](%%rax), %%rbp\n\t"
		     "mov %c[r8](%%rax),  %%r8\n\t"
		     "mov %c[r9](%%rax),  %%r9\n\t"
		     "mov %c[r10](%%rax), %%r10\n\t"
		     "mov %c[r11](%%rax), %%r11\n\t"
		     "mov %c[r12](%%rax), %%r12\n\t"
		     "mov %c[r13](%%rax), %%r13\n\t"
		     "mov %c[r14](%%rax), %%r14\n\t"
		     "mov %c[r15](%%rax), %%r15\n\t"

		     /* Enter the guest */
		     "mov %c[vmcb](%%rax), %%rax\n\t"
		     "vmload %%rax\n\t"
		     "vmrun %%rax\n\t"
		     "vmsave %%rax\n\t"

		     /* Back from #VMEXIT: restore the host FS/GS/TR/... */
		     "mov (%%rsp), %%rax\n\t"
		     "vmload %%rax\n\t"

		     /* Save guest registers */
		     "mov 8(%%rsp), %%rax\n\t"
		     "mov %%rbx, %c[rbx](%%rax)\n\t"
		     "mov %%rcx, %c[rcx](%%rax)\n\t"
		     "mov %%rdx, %c[rdx](%%rax)\n\t"
		     "mov %%rsi, %c[rsi](%%rax)\n\t"
		     "mov %%rdi, %c[rdi](%%rax)\n\t"
		     "mov %%rbp, %c[rbp](%%rax)\n\t"
		     "mov %%r8,  %c[r8](%%rax)\n\t"
		     "mov %%r9,  %c[r9](%%rax)\n\t"
		     "mov %%r10, %c[r10](%%rax)\n\t"
		     "mov %%r11, %c[r11](%%rax)\n\t"
		     "mov %%r12, %c[r12](%%rax)\n\t"
		     "mov %%r13, %c[r13](%%rax)\n\t"
		     "mov %%r14, %c[r14](%%rax)\n\t"
		     "mov %%r15, %c[r15](%%rax)\n\t"

		     "add $8, %%rsp\n\t"
		     "pop %%rax\n\t"
		     "pop %%rbp\n\t"
		     : "+a"(context), "+D"(host_pa)
		     :
		       [vmcb]"i"(offsetof(struct vcpu_hw_context, vmcb_pa)),
		       [rbx]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_RBX])),
		       [rcx]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_RCX])),
		       [rdx]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_RDX])),
		       [rsi]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_RSI])),
		       [rdi]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_RDI])),
		       [rbp]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_RBP])),
		       [r8]"i"(offsetof(struct vcpu_hw_context,  g_regs[GUEST_REGS_R8])),
		       [r9]"i"(offsetof(struct vcpu_hw_context,  g_regs[GUEST_REGS_R9])),
		       [r10]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_R10])),
		       [r11]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_R11])),
		       [r12]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_R12])),
		       [r13]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_R13])),
		       [r14]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_R14])),
		       [r15]"i"(offsetof(struct vcpu_hw_context, g_regs[GUEST_REGS_R15]))
		     : "cc", "memory", "rbx", "rcx", "rdx", "rsi",
		       "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15");

	/* Pending host interrupts stay held until both IF and GIF are set */
	arch_cpu_irq_disable();
	stgi();

	context->g_regs[GUEST_REGS_RAX] = vmcb->rax;

	/* The TLB flush (if any) was done by this VMRUN */
	vmcb->tlb_control = 0;

	/* The pending host interrupt (if any) is taken here */
	arch_cpu_irq_enable();

	arch_guest_handle_vm_exit(context);
}

int amd_setup_vm_control(struct vcpu_hw_context *context)
{
	int rc;

	context->vmcb = (struct vmcb *)alloc_zeroed_page(&context->vmcb_pa);
	if (!context->vmcb) {
		X86_DEBUG_LOG(svm, LVL_ERR, "Failed to allocate VMCB\n");
		return VMM_ENOMEM;
	}

	rc = svm_set_control_params(context);
	if (rc != VMM_OK) {
		vmm_host_free_pages((virtual_addr_t)context->vmcb, 1);
		context->vmcb = NULL;
		return rc;
	}

	svm_set_vm_to_powerup_state(context);

	context->vcpu_run = svm_vcpu_run;
	context->vcpu_exit = svm_vcpu_exit;
	context->get_guest_state = svm_get_guest_state;
	context->set_guest_rip = svm_set_guest_rip;
	context->set_guest_rsp = svm_set_guest_rsp;

	return VMM_OK;
}

static int enable_svm(struct cpuinfo_x86 *c)
{
	physical_addr_t hsave_pa;
	u32 a, b, ecx, edx;

	if (!c->hw_virt_available) {
		X86_DEBUG_LOG(svm, LVL_ERR, "SVM is not available.\n");
		return VMM_EFAIL;
	}

	if (cpu_read_msr(MSR_VM_CR) & VM_CR_SVMDIS) {
		X86_DEBUG_LOG(svm, LVL_ERR, "SVM is disabled by firmware.\n");
		return VMM_EFAIL;
	}

	cpuid(AMD_CPUID_EXTENDED_SVM_IDENTIFIER, &a, &b, &ecx, &edx);
	if (!(edx & SVM_FEATURE_NPT)) {
		X86_DEBUG_LOG(svm, LVL_ERR,
			      "Nested paging is required but not available.\n");
		return VMM_EFAIL;
	}
	svm_has_nrips = !!(edx & SVM_FEATURE_NRIP);

	/* Before SVM instructions can be used, EFER.SVME must be set */
	cpu_write_msr(MSR_EFER, cpu_read_msr(MSR_EFER) | EFER_SVME);

	host_save_area = alloc_zeroed_page(&hsave_pa);
	host_vmsave_area = alloc_zeroed_page(&host_vmsave_pa);
	if (!host_save_area || !host_vmsave_area) {
		X86_DEBUG_LOG(svm, LVL_ERR, "Failed to allocate host save areas.\n");
		return VMM_ENOMEM;
	}

	cpu_write_msr(MSR_K8_VM_HSAVE_PA, hsave_pa);

	x86_guest_xsave_init();

	vmm_printf("SVM: nested paging, %u ASIDs%s\n", b,
		   svm_has_nrips ? ", next RIP save" : "");

	return VMM_OK;
}

int amd_init(struct cpuinfo_x86 *cpuinfo)
{
	/* FIXME: SMP: This should be done by all CPUs? */
	if (enable_svm(cpuinfo) != VMM_OK) {
		X86_DEBUG_LOG(svm, LVL_ERR, "ERROR: Failed to enable virtual machine.\n");
		return VMM_EFAIL;
	}

	return VMM_OK;
}
