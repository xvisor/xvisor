/**
 * Copyright (c) 2004, Intel Corporation.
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
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 * @file intel_vmcs.c
 * @author Himanshu Chauhan
 * @brief Intel VMCS setup functions.
 * Largely derived from Intel code available online.
 */

#include <vmm_types.h>
#include <vmm_compiler.h>
#include <vmm_host_aspace.h>
#include <processor_flags.h>
#include <libs/bitops.h>
#include <libs/stringlib.h>
#include <vmm_error.h>
#include <vmm_stdio.h>
#include <vmm_manager.h>
#include <cpu_interrupts.h>
#include <cpu_features.h>
#include <control_reg_access.h>
#include <vmm_guest_aspace.h>
#include <vm/vmcs.h>
#include <vm/vmx.h>
#include <vm/ept.h>
#include <x86_debug_log.h>

DEFINE_X86_DEBUG_LOG_SUBSYS_LEVEL(vmcs, X86_DEBUG_LOG_LVL_INFO);

#define BYTES_PER_LONG (BITS_PER_LONG/8)

static int __unused __read_mostly opt_vpid_enabled = 1;
static int __unused __read_mostly opt_unrestricted_guest_enabled = 1;

/*
 * These two parameters are used to config the controls for Pause-Loop Exiting:
 * ple_gap:    upper bound on the amount of time between two successive
 *             executions of PAUSE in a loop.
 * ple_window: upper bound on the amount of time a guest is allowed to execute
 *	       in a PAUSE loop.
 * Time is measured based on a counter that runs at the same rate as the TSC,
 * refer SDM volume 3b section 21.6.13 & 22.1.3.
 */
static unsigned int __unused __read_mostly ple_gap = 41;
static unsigned int __unused __read_mostly ple_window = 4096;

static u32 vmx_basic_msr_low __read_mostly;
static u32 vmx_basic_msr_high __read_mostly;
static u32 vmx_misc_msr_low __read_mostly;
static u32 vmx_misc_msr_high __read_mostly;

/* Dynamic (run-time adjusted) execution control flags. */
u32 vmx_pin_based_exec_control __read_mostly;
u32 vmx_pin_based_exec_default1 __read_mostly;
u32 vmx_pin_based_exec_default0 __read_mostly;

u32 vmx_cpu_based_exec_control __read_mostly;
u32 vmx_cpu_based_exec_default1 __read_mostly;
u32 vmx_cpu_based_exec_default0 __read_mostly;

u32 vmx_secondary_exec_control __read_mostly;
u32 vmx_secondary_exec_default1 __read_mostly;
u32 vmx_secondary_exec_default0 __read_mostly;

u32 vmx_vmexit_control __read_mostly;
u32 vmx_vmexit_default1 __read_mostly;
u32 vmx_vmexit_default0 __read_mostly;

u32 vmx_vmentry_control __read_mostly;
u32 vmx_vmentry_default1 __read_mostly;
u32 vmx_vmentry_default0 __read_mostly;
u32 cpu_has_vmx_ept_2mb __read_mostly;

u64 vmx_ept_vpid_cap __read_mostly;
u32 vmx_on_size __read_mostly;
u8 cpu_has_vmx_ins_outs_instr_info __read_mostly;
u32 vmxon_region_size __read_mostly;
u32 vmxon_region_nr_pages __read_mostly;

u32 vmcs_revision_id __read_mostly;

static void __init vmx_display_features(void)
{
	int printed = 0;

	vmm_printf("VMX: Supported advanced features:\n");

#define P(p,s) if ( p ) { vmm_printf(" - %s\n", s); printed = 1; }
	P(cpu_has_vmx_virtualize_apic_accesses, "APIC MMIO access virtualisation");
	P(cpu_has_vmx_tpr_shadow, "APIC TPR shadow");
	P(cpu_has_vmx_ept, "Extended Page Tables (EPT)");
	P(cpu_has_vmx_vpid, "Virtual-Processor Identifiers (VPID)");
	P(cpu_has_vmx_vnmi, "Virtual NMI");
	P(cpu_has_vmx_msr_bitmap, "MSR direct-access bitmap");
	P(cpu_has_vmx_unrestricted_guest, "Unrestricted Guest");
#undef P

	if (!printed)
		vmm_printf(" - none\n");

	if (cpu_has_vmx_ept_2mb)
		vmm_printf("EPT supports 2MB super page.\n");
}

/* VMX copabilities detection */
/* Intel IA-32 manual 3B 27.5.1 p. 222 */
void vmx_detect_capability(void)
{
	cpu_read_msr32(MSR_IA32_VMX_BASIC, &vmx_basic_msr_high,
                       &vmx_basic_msr_low);

	cpu_read_msr32(MSR_IA32_VMX_MISC, &vmx_misc_msr_high,
		       &vmx_misc_msr_low);

	if (!(vmx_misc_msr_low & (0x1UL << 5)))
		vmm_panic("CPU doesn't supports the mandated unrestricted guest mode!\n");

	/* save the revision_id */
	vmcs_revision_id = vmx_basic_msr_low;

	X86_DEBUG_LOG(vmcs, LVL_VERBOSE, "%s: Basic MSR: 0x%lx\n", __func__, cpu_read_msr(MSR_IA32_VMX_BASIC));
	X86_DEBUG_LOG(vmcs, LVL_VERBOSE, "%s: Basic low: 0x%x\n", __func__, vmx_basic_msr_low);

	vmxon_region_size = VMM_ROUNDUP2_PAGE_SIZE(vmx_basic_msr_high
						   & 0x1ffful);
	X86_DEBUG_LOG(vmcs, LVL_VERBOSE, "%s: VMXON Region Size: 0x%x\n", __func__, vmxon_region_size);

	vmxon_region_nr_pages = VMM_SIZE_TO_PAGE(vmxon_region_size);

	/* Determine the default1 and default0 for control msrs
	 *
	 * Intel IA-32 manual 3B Appendix G.3
	 *
	 * bit == 0 in msr high word ==> must be zero (default0, allowed1)
	 * bit == 1 in msr low word ==> must be one (default1, allowed0)
	 *
	 */
	if (!(vmx_basic_msr_high & (1u << 23))) {
		/* PIN BASED CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_PINBASED_CTLS,
			     &vmx_pin_based_exec_default1,
			     &vmx_pin_based_exec_default0);

		/* PROCESSOR(CPU) BASED CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_PROCBASED_CTLS,
			     &vmx_cpu_based_exec_default1,
			     &vmx_cpu_based_exec_default0);

		/* VMEXIT CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_EXIT_CTLS,
			     &vmx_vmexit_default1,
			     &vmx_vmexit_default0);

		/* VMENTRY CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_ENTRY_CTLS,
			     &vmx_vmentry_default1,
			     &vmx_vmentry_default0);
	} else { /* if the 55 bit is 1 */
		/* PIN BASED CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_TRUE_PINBASED_CTLS,
			     &vmx_pin_based_exec_default1,
			     &vmx_pin_based_exec_default0);

		/* PROCESSOR(CPU) BASED CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_TRUE_PROCBASED_CTLS,
			     &vmx_cpu_based_exec_default1,
			     &vmx_cpu_based_exec_default0);

		/* VMEXIT CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_TRUE_EXIT_CTLS,
			     &vmx_vmexit_default1,
			     &vmx_vmexit_default0);

		/* VMENTRY CONTROL */
		cpu_read_msr32(MSR_IA32_VMX_TRUE_ENTRY_CTLS,
			     &vmx_vmentry_default1,
			     &vmx_vmentry_default0);
	}

	/* detect EPT and VPID capability */
	if (vmx_cpu_based_exec_default1
            & CPU_BASED_ACTIVATE_SECONDARY_CONTROLS) {
		cpu_read_msr32(MSR_IA32_VMX_PROCBASED_CTLS2,
			     &vmx_secondary_exec_default1,
			     &vmx_secondary_exec_default0);

		/* The IA32_VMX_EPT_VPID_CAP MSR exists only when EPT or VPID available */
		if (vmx_secondary_exec_default1
		    & (SECONDARY_EXEC_ENABLE_EPT
		       | SECONDARY_EXEC_ENABLE_VPID)) {
			vmx_ept_vpid_cap = cpu_read_msr(MSR_IA32_VMX_EPT_VPID_CAP);
		} else
			vmx_ept_vpid_cap = 0;
	}

	if (!vmx_pin_based_exec_control) {
		/* First time through. */
		vmcs_revision_id = vmx_basic_msr_low;
		vmx_pin_based_exec_control = vmx_pin_based_exec_default1;
		vmx_cpu_based_exec_control = vmx_cpu_based_exec_default1;
		vmx_secondary_exec_control &= vmx_secondary_exec_default0;
		vmx_secondary_exec_control &= vmx_secondary_exec_default1;
		vmx_secondary_exec_control |= vmx_secondary_exec_default1;
		vmx_vmexit_control	   = vmx_vmexit_default1;
		vmx_vmentry_control	   = vmx_vmentry_default1;
		cpu_has_vmx_ins_outs_instr_info = !!(vmx_basic_msr_high & (1U<<22));
		vmx_display_features();
	}
}

struct vmcs *alloc_vmcs(void)
{
	struct vmcs *vmcs;

	vmcs  = (struct vmcs *)vmm_host_alloc_pages(1, /* number of pages */
						    VMM_MEMORY_FLAGS_IO);

	memset (( char *)vmcs, 0, (1 * PAGE_SIZE));

	return vmcs;
}

void *alloc_vmx_on_region(void)
{
	void *vmcs;

	vmcs  = (void *)vmm_host_alloc_pages(vmxon_region_nr_pages, /* number of pages */
					     VMM_MEMORY_FLAGS_IO);

	if (!vmcs)
		return NULL;

	memset (( char *)vmcs, 0, (vmxon_region_nr_pages * PAGE_SIZE));

	return vmcs;
}

struct vmcs *current_vmcs(physical_addr_t *phys)
{
        physical_addr_t vmcs_phys = 0;
        virtual_addr_t vmcs_virt = 0;

        vmcs_phys = __vmptrst();

        /* There is not current VMCS */
        if (!vmcs_phys || vmcs_phys == 0xFFFFFFFFFFFFFFFFULL) {
                X86_DEBUG_LOG(vmcs, LVL_ERR, "%s: There is not active(current) VMCS on this "
		       "logical processor.\n", __func__);
                return NULL;
        }

        if (vmm_host_pa2va(vmcs_phys, &vmcs_virt) != VMM_OK) {
                X86_DEBUG_LOG(vmcs, LVL_ERR, "%s: Could not find virtual address for current VMCS\n", __func__);
                return NULL;
        }

	if (phys)
		*phys = vmcs_phys;

        return (struct vmcs *)(vmcs_virt);
}

struct vmcs* create_vmcs(void)
{
	/* verify settings */

	/* IA-32 SDM Vol 3B: VMCS size is never greater than 4kB. */
	if ((vmx_basic_msr_high & 0x1fff) > PAGE_SIZE) {
		X86_DEBUG_LOG(vmcs, LVL_ERR, "VMCS size larger than 4K\n");
		return NULL;
	}

	/* IA-32 SDM Vol 3B: 64-bit CPUs always have VMX_BASIC_MSR[48]==0. */
	if (vmx_basic_msr_high & (1u<<16)) {
		X86_DEBUG_LOG(vmcs, LVL_ERR, "VMX_BASIC_MSR[48] = 1\n");
		return NULL;
	}

	/* Require Write-Back (WB) memory type for VMCS accesses. */
	if (((vmx_basic_msr_high >> 18) & 15) != 6) {
		X86_DEBUG_LOG(vmcs, LVL_ERR, "Write-back memory required for VMCS\n");
		return NULL;
	}

	/* Alloc a page for vmcs */
	struct vmcs* vmcs = alloc_vmcs();

	vmcs->revision_id = vmcs_revision_id;

	return vmcs;
}

/*
 * Base address of the host TSS, decoded from the 16-byte long mode
 * system descriptor that the current TR selector points to in the GDT.
 */
static u64 vmx_host_tr_base(u64 gdt_base)
{
	u16 tr;
	u32 *desc;
	u64 base;

	__asm__ __volatile__("str %0" : "=r"(tr));
	desc = (u32 *)(unsigned long)(gdt_base + (tr & ~0x7));

	base = ((desc[0] >> 16) & 0xffff) |		/* base 15:0 */
	       ((u64)(desc[1] & 0xff) << 16) |		/* base 23:16 */
	       ((u64)(desc[1] & 0xff000000)) |		/* base 31:24 */
	       ((u64)desc[2] << 32);			/* base 63:32 */

	return base;
}

static void vmcs_init_host_env(void)
{
	struct {
		u16 limit;
		u64 base;
	} __attribute__ ((packed)) xdt;

	/* Host control registers. */
	__vmwrite(HOST_CR0, read_cr0());
	__vmwrite(HOST_CR3, read_cr3());
	__vmwrite(HOST_CR4, read_cr4());

	/* Host data selectors. */
	__vmwrite(HOST_CS_SELECTOR, (u16)VMM_CODE_SEG_SEL);
	__vmwrite(HOST_SS_SELECTOR, 0);
	__vmwrite(HOST_DS_SELECTOR, 0);
	__vmwrite(HOST_ES_SELECTOR, 0);
	__vmwrite(HOST_FS_SELECTOR, 0);
	__vmwrite(HOST_GS_SELECTOR, 0);
	__vmwrite(HOST_TR_SELECTOR, (u16)VMM_TSS_SEG_SEL);

	__vmwrite(HOST_FS_BASE, 0);
	__vmwrite(HOST_GS_BASE, read_msr(MSR_GS_BASE));

	/* GDT */
	__asm__ __volatile__ ("sgdt (%0) \n" :: "a"(&xdt) : "memory");
	__vmwrite(HOST_GDTR_BASE, xdt.base);

	/*
	 * VM exit loads TR with this base. It must be the real TSS: the
	 * host IDT uses IST stacks, which the CPU finds through the TSS.
	 * A wrong base makes the first IST interrupt after a VM exit
	 * fault and escalate to a (host) triple fault.
	 */
	__vmwrite(HOST_TR_BASE, vmx_host_tr_base(xdt.base));

	vmm_printf("GDT Base: %lx limt: %u\n", xdt.base, xdt.limit);
	/* IDT */
	__asm__ __volatile__ ("sidt (%0) \n" :: "a"(&xdt) : "memory");
	__vmwrite(HOST_IDTR_BASE, xdt.base);
	vmm_printf("SIDT Base: %lx limt: %u\n", xdt.base, xdt.limit);

	/* Host SYSENTER CS:RIP. */
	__vmwrite(HOST_IA32_SYSENTER_CS, 0);
	__vmwrite(HOST_IA32_SYSENTER_EIP, 0);
	__vmwrite(HOST_IA32_SYSENTER_ESP, 0);
	__vmwrite(HOST_IA32_PAT, read_msr(MSR_IA32_CR_PAT));
	__vmwrite(HOST_IA32_EFER, EFER_LMA | EFER_LME);
}

/*
 * ---------------------------------------------------------------------
 * VMCS execution control setup
 * ---------------------------------------------------------------------
 *
 * Every VMX control field has an associated capability MSR which tells
 * which bits are "allowed-0" (may be cleared) and "allowed-1" (may be
 * set). vmx_detect_capability() stores them as:
 *
 *   <ctl>_default0 : bits which MUST be 1 (the low dword of the MSR)
 *   <ctl>_default1 : bits which MAY be 1  (the high dword of the MSR)
 *
 * vmx_adjust_controls() merges the bits we want with these
 * constraints. Bits that are "required" by us but not supported by the
 * processor are a fatal configuration error.
 */
static u32 vmx_adjust_controls(const char *name, u32 required,
			       u32 optional, u32 must_be_1,
			       u32 may_be_1)
{
	u32 ctl = (required | optional | must_be_1) & may_be_1;

	if ((ctl & required) != required)
		vmm_panic("VMX: %s controls 0x%x required but processor "
			  "only allows 0x%x\n", name, required, may_be_1);

	return ctl;
}

/*
 * Pin based controls:
 *  - External interrupts always cause a VM exit. Physical interrupts
 *    belong to the host (timers, disks, ...). We do NOT acknowledge the
 *    interrupt on exit, so it stays pending in the host LAPIC and is
 *    delivered through the host IDT as soon as the host re-enables
 *    interrupts after the VM exit.
 *  - NMIs exit as well so that a host NMI is never delivered to guest.
 */
static void vmx_setup_pin_controls(void)
{
	u32 ctl = vmx_adjust_controls("pin-based",
				      PIN_BASED_EXT_INTR_MASK
				      | PIN_BASED_NMI_EXITING,
				      0,
				      vmx_pin_based_exec_default0,
				      vmx_pin_based_exec_default1);

	__vmwrite(PIN_BASED_VM_EXEC_CONTROL, ctl);
}

/*
 * Primary processor based controls:
 *  - HLT exits so that an idle guest gives up the physical CPU.
 *  - Every port I/O exits (unconditional I/O exiting, no I/O bitmap).
 *    Guests must never touch real host ports, and every legacy PC port
 *    which has no emulator behaves like an empty ISA bus.
 *  - MSR accesses are filtered through the MSR bitmap.
 *  - CR8 (TPR) accesses exit. Without a TPR shadow, a guest CR8 write
 *    would otherwise change the *host* LAPIC TPR.
 *  - MONITOR/MWAIT exit (we do not advertise them, #UD is injected).
 *  - CR3 load/store and INVLPG do NOT exit: EPT virtualises the
 *    guest physical address space so the guest owns its page tables.
 *  - Interrupt window exiting is toggled at runtime (see vmx.c).
 */
static u32 vmx_setup_proc_controls(void)
{
	u32 ctl = vmx_adjust_controls("cpu-based",
				      CPU_BASED_HLT_EXITING
				      | CPU_BASED_UNCOND_IO_EXITING
				      | CPU_BASED_ACTIVATE_MSR_BITMAP
				      | CPU_BASED_CR8_LOAD_EXITING
				      | CPU_BASED_CR8_STORE_EXITING
				      | CPU_BASED_ACTIVATE_SECONDARY_CONTROLS,
				      CPU_BASED_MWAIT_EXITING
				      | CPU_BASED_MONITOR_EXITING,
				      vmx_cpu_based_exec_default0,
				      vmx_cpu_based_exec_default1);

	/*
	 * The "true" capability MSRs allow CR3 load/store exiting to be
	 * turned off. Make sure we really cleared them if allowed.
	 */
	ctl &= ~((CPU_BASED_CR3_LOAD_EXITING | CPU_BASED_CR3_STORE_EXITING
		  | CPU_BASED_INVLPG_EXITING) & ~vmx_cpu_based_exec_default0);

	__vmwrite(CPU_BASED_VM_EXEC_CONTROL, ctl);

	return ctl;
}

/*
 * Secondary processor based controls:
 *  - EPT: hardware second level translation (GPA -> HPA).
 *  - VPID: tag guest TLB entries so that a VM exit doesn't flush them.
 *  - Unrestricted guest: the guest may run in real mode and in
 *    protected mode without paging natively. This is what lets us run
 *    unmodified BIOS firmware (SeaBIOS/coreboot) without emulation.
 */
static void vmx_setup_secondary_controls(void)
{
	u32 ctl = vmx_adjust_controls("secondary",
				      SECONDARY_EXEC_ENABLE_EPT
				      | SECONDARY_EXEC_ENABLE_VPID
				      | SECONDARY_EXEC_UNRESTRICTED_GUEST,
				      0,
				      vmx_secondary_exec_default0,
				      vmx_secondary_exec_default1);

	__vmwrite(SECONDARY_VM_EXEC_CONTROL, ctl);
}

/*
 * VM entry controls:
 *  - Load guest IA32_EFER and IA32_PAT from the VMCS. This gives the
 *    guest private copies of these MSRs.
 *  - "IA-32e mode guest" is NOT set here. The guest starts in real mode
 *    and the bit is managed when the guest enables long mode (CR0.PG
 *    with EFER.LME set). See vmx_update_long_mode().
 */
static u32 vmx_setup_entry_controls(void)
{
	u32 ctl = vmx_adjust_controls("vm-entry",
				      VM_ENTRY_LOAD_GUEST_EFER
				      | VM_ENTRY_LOAD_GUEST_PAT,
				      VM_ENTRY_LOAD_DEBUG_CONTROLS,
				      vmx_vmentry_default0,
				      vmx_vmentry_default1);

	ctl &= ~VM_ENTRY_IA32E_MODE;
	__vmwrite(VM_ENTRY_CONTROLS, ctl);

	return ctl;
}

/*
 * VM exit controls:
 *  - Host is always 64-bit.
 *  - Save guest EFER/PAT and restore the host values.
 *  - VM_EXIT_ACK_INTR_ON_EXIT is deliberately NOT set. If it were, the
 *    processor would acknowledge the external interrupt at exit and the
 *    host would have to dispatch the vector by hand. Leaving it pending
 *    in the LAPIC lets the normal host IDT path handle it.
 */
static void vmx_setup_exit_controls(void)
{
	u32 ctl = vmx_adjust_controls("vm-exit",
				      VM_EXIT_IA32E_MODE
				      | VM_EXIT_SAVE_GUEST_EFER
				      | VM_EXIT_LOAD_HOST_EFER
				      | VM_EXIT_SAVE_GUEST_PAT
				      | VM_EXIT_LOAD_HOST_PAT,
				      VM_EXIT_SAVE_DBG_CTRL,
				      vmx_vmexit_default0,
				      vmx_vmexit_default1);

	ctl &= ~VM_EXIT_ACK_INTR_ON_EXIT;
	__vmwrite(VM_EXIT_CONTROLS, ctl);
}

/*
 * ---------------------------------------------------------------------
 * MSR bitmap and guest MSR switching
 * ---------------------------------------------------------------------
 *
 * The 4K MSR bitmap is split in four 1K quarters (Intel SDM 25.6.9):
 *   0x000 read  bitmap for MSRs 0x00000000 - 0x00001fff
 *   0x400 read  bitmap for MSRs 0xc0000000 - 0xc0001fff
 *   0x800 write bitmap for MSRs 0x00000000 - 0x00001fff
 *   0xc00 write bitmap for MSRs 0xc0000000 - 0xc0001fff
 * A set bit means the access causes a VM exit. MSRs outside these
 * ranges always exit.
 *
 * We start with everything intercepted and open up only MSRs whose
 * guest value is context switched by hardware (VMCS guest area or the
 * MSR load/store area). Every other MSR is emulated in the exit handler
 * so that the guest can never modify a real host MSR.
 */
#define VMX_MSR_BITMAP_READ	0x1
#define VMX_MSR_BITMAP_WRITE	0x2

static void vmx_msr_passthrough(struct vcpu_hw_context *context,
				u32 msr, int type)
{
	u8 *bitmap = (u8 *)context->icept_table.msr_table_virt;
	u32 base;

	if (msr <= 0x1fff) {
		base = 0x000;
	} else if (msr >= 0xc0000000 && msr <= 0xc0001fff) {
		base = 0x400;
		msr &= 0x1fff;
	} else {
		return;
	}

	if (type & VMX_MSR_BITMAP_READ)
		bitmap[base + (msr / 8)] &= ~(1 << (msr % 8));
	if (type & VMX_MSR_BITMAP_WRITE)
		bitmap[0x800 + base + (msr / 8)] &= ~(1 << (msr % 8));
}

/*
 * MSRs which are not part of the VMCS guest-state area but whose
 * guest value must survive VM exits and host context switches. The
 * processor loads them from the area on VM entry and stores the guest
 * values back on VM exit. The host never uses SYSCALL/SWAPGS so it
 * doesn't need its own values restored.
 */
static const u32 vmx_switched_msrs[] = {
	MSR_STAR,
	MSR_LSTAR,
	MSR_CSTAR,
	MSR_SYSCALL_MASK,
	MSR_SHADOW_GS_BASE,
};

static int vmx_setup_msr_area(struct vcpu_hw_context *context)
{
	u32 i;
	virtual_addr_t va;

	va = vmm_host_alloc_pages(1, VMM_MEMORY_FLAGS_NORMAL);
	if (!va)
		return VMM_ENOMEM;
	memset((void *)va, 0, VMM_PAGE_SIZE);

	if (vmm_host_va2pa(va, &context->msr_area_pa) != VMM_OK)
		return VMM_EFAIL;

	context->msr_area = (struct vmx_msr_entry *)va;
	context->msr_count = array_size(vmx_switched_msrs);

	for (i = 0; i < context->msr_count; i++) {
		context->msr_area[i].index = vmx_switched_msrs[i];
		context->msr_area[i].mbz = 0;
		context->msr_area[i].data = 0; /* architectural reset value */
		vmx_msr_passthrough(context, vmx_switched_msrs[i],
				    VMX_MSR_BITMAP_READ | VMX_MSR_BITMAP_WRITE);
	}

	/* The same area serves both as entry-load and as exit-store list */
	__vmwrite(VM_ENTRY_MSR_LOAD_ADDR, context->msr_area_pa);
	__vmwrite(VM_ENTRY_MSR_LOAD_COUNT, context->msr_count);
	__vmwrite(VM_EXIT_MSR_STORE_ADDR, context->msr_area_pa);
	__vmwrite(VM_EXIT_MSR_STORE_COUNT, context->msr_count);
	__vmwrite(VM_EXIT_MSR_LOAD_COUNT, 0);

	return VMM_OK;
}

/* Read a guest MSR kept in the VM-entry/VM-exit MSR area. */
int vmx_read_guest_msr(struct vcpu_hw_context *context, u32 msr, u64 *val)
{
	unsigned int i;

	for (i = 0; i < context->msr_count; i++) {
		if (context->msr_area[i].index == msr) {
			*val = context->msr_area[i].data;
			return VMM_OK;
		}
	}

	return VMM_ENOENT;
}

/* Write a guest MSR kept in the VM-entry/VM-exit MSR area. */
int vmx_write_guest_msr(struct vcpu_hw_context *context, u32 msr, u64 val)
{
	unsigned int i;

	for (i = 0; i < context->msr_count; i++) {
		if (context->msr_area[i].index == msr) {
			context->msr_area[i].data = val;
			return VMM_OK;
		}
	}

	return VMM_ENOENT;
}

int vmx_set_control_params(struct vcpu_hw_context *context)
{
	int rc = VMM_OK;
	/*
	 * VPIDs tag TLB entries, so they must differ between all vCPUs of
	 * all guests: derive them from the system wide vCPU id, not the
	 * per guest subid. VPID 0 is reserved for VMX root operation (the
	 * host).
	 */
	u32 vcpu_id = context->assoc_vcpu->id + 1;

	vmx_setup_pin_controls();
	context->vmx_proc_ctls = vmx_setup_proc_controls();
	vmx_setup_secondary_controls();
	context->vmx_entry_ctls = vmx_setup_entry_controls();
	vmx_setup_exit_controls();

	/*
	 * I/O bitmaps are unused (unconditional I/O exiting) but some
	 * processors still validate the addresses, so point them at the
	 * per vCPU table allocated by cpu_init_vcpu_hw_context().
	 */
	__vmwrite(IO_BITMAP_A, context->icept_table.io_table_phys);
	__vmwrite(IO_BITMAP_B, context->icept_table.io_table_phys
		  + VMM_PAGE_SIZE);

	/* Intercept every MSR by default, then open the safe ones. */
	memset((void *)context->icept_table.msr_table_virt, 0xff,
	       VMM_PAGE_SIZE);
	__vmwrite(MSR_BITMAP, context->icept_table.msr_table_phys);

	/* Part of the VMCS guest state area: switched by hardware. */
	vmx_msr_passthrough(context, MSR_FS_BASE,
			    VMX_MSR_BITMAP_READ | VMX_MSR_BITMAP_WRITE);
	vmx_msr_passthrough(context, MSR_GS_BASE,
			    VMX_MSR_BITMAP_READ | VMX_MSR_BITMAP_WRITE);
	vmx_msr_passthrough(context, MSR_IA32_SYSENTER_CS,
			    VMX_MSR_BITMAP_READ | VMX_MSR_BITMAP_WRITE);
	vmx_msr_passthrough(context, MSR_IA32_SYSENTER_ESP,
			    VMX_MSR_BITMAP_READ | VMX_MSR_BITMAP_WRITE);
	vmx_msr_passthrough(context, MSR_IA32_SYSENTER_EIP,
			    VMX_MSR_BITMAP_READ | VMX_MSR_BITMAP_WRITE);
	vmx_msr_passthrough(context, MSR_IA32_CR_PAT,
			    VMX_MSR_BITMAP_READ | VMX_MSR_BITMAP_WRITE);
	/* Reading the TSC is harmless (TSC offsetting applies) */
	vmx_msr_passthrough(context, MSR_IA32_TSC, VMX_MSR_BITMAP_READ);

	if ((rc = vmx_setup_msr_area(context)) != VMM_OK) {
		X86_DEBUG_LOG(vmcs, LVL_ERR, "MSR area setup failed: %d\n", rc);
		return rc;
	}

	/* Set up the VCPU's guest extended page tables */
	if ((rc = setup_ept(context)) != VMM_OK) {
		X86_DEBUG_LOG(vmcs, LVL_ERR, "EPT Setup failed with error: %d\n", rc);
		return rc;
	}

	__vmwrite(EPT_POINTER, context->eptp);
	__vmwrite(VIRTUAL_PROCESSOR_ID, vcpu_id);

	/* Initialize host save area */
	vmcs_init_host_env();

	return VMM_OK;
}

void vmx_save_host_state(struct vcpu_hw_context *context)
{
	unsigned long rsp;

	/*
	 * Skip end of cpu_user_regs when entering the hypervisor because the
	 * CPU does not save context onto the stack. SS,RSP,CS,RIP,RFLAGS,etc
	 * all get saved into the VMCS instead.
	 */
	__asm__ __volatile__ ("movq %%rsp, %0 \n\t" : "=r"(rsp));
	__vmwrite(HOST_RSP, rsp);
}

/*
 * CR0 bits owned by the hypervisor:
 *  - NE: VMX operation requires CR0.NE=1 in the real CR0. The guest
 *        (e.g. a BIOS at reset) may want it 0, so it sees a shadow.
 *  - PG: Paging enable transitions change EFER.LMA and the "IA-32e
 *        mode guest" entry control, and in PAE mode require the PDPTEs
 *        to be loaded. We handle those in the CR access exit.
 * All other bits (PE, CD, NW, WP, TS, ...) are owned by the guest.
 */
#define VMX_CR0_HOST_OWNED	(X86_CR0_NE | X86_CR0_PG)

/*
 * CR4 bits owned by the hypervisor:
 *  - VMXE: must be 1 while in VMX operation; the guest sees it as 0
 *          and any attempt to set it raises #GP (we hide VMX in CPUID).
 */
#define VMX_CR4_HOST_OWNED	(X86_CR4_VMXE)

/*
 * Compute the value that has to be put in the real (VMCS) CR0 for a
 * guest visible CR0 value. The fixed-1 bits are forced on, except for
 * PE and PG which unrestricted guest mode allows to be 0.
 */
u64 vmx_guest_real_cr0(u64 guest_cr0)
{
	u64 fixed0 = vmx_cr0_fixed0 & ~(X86_CR0_PE | X86_CR0_PG);

	return (guest_cr0 | fixed0) & vmx_cr0_fixed1;
}

/* Same as above for CR4 (VMXE is part of CR4 fixed-1 bits). */
u64 vmx_guest_real_cr4(u64 guest_cr4)
{
	return (guest_cr4 | vmx_cr4_fixed0) & vmx_cr4_fixed1;
}

#define DB_VECTOR                                       1
#define NMI_VECTOR                                      2
#define PF_VECTOR                                       14
#define AC_VECTOR                                       17

/*
 * Put the vCPU in the architectural power-on/RESET state
 * (Intel SDM Vol. 3A, Table 10-1 "IA-32 Processor States Following
 * Power-up, Reset, or INIT").
 *
 * The first instruction is fetched from CS.base + RIP = 0xFFFFFFF0.
 * The guest address space maps the BIOS image both just below 1MiB
 * and as an alias just below 4GiB, exactly like a real chipset.
 */
void vmx_set_vm_to_powerup_state(struct vcpu_hw_context *context)
{
	/* CR0 = 0x60000010: CD, NW and ET set; protection and paging off */
	context->vmx_cr0_shadow = X86_CR0_ET | X86_CR0_CD | X86_CR0_NW;
	context->vmx_cr4_shadow = 0;
	context->vmx_xcr0 = 1;		/* reset value: x87 state only */

	__vmwrite(GUEST_CR0, vmx_guest_real_cr0(context->vmx_cr0_shadow));
	__vmwrite(CR0_GUEST_HOST_MASK, VMX_CR0_HOST_OWNED);
	__vmwrite(CR0_READ_SHADOW, context->vmx_cr0_shadow);

	__vmwrite(GUEST_CR3, 0);

	__vmwrite(GUEST_CR4, vmx_guest_real_cr4(context->vmx_cr4_shadow));
	__vmwrite(CR4_GUEST_HOST_MASK, VMX_CR4_HOST_OWNED);
	__vmwrite(CR4_READ_SHADOW, context->vmx_cr4_shadow);

	/*
	 * Data segments: selector 0, base 0, limit 64K, read/write data
	 * segment, accessed, present (access rights 0x93).
	 */
#define VMX_RESET_DATA_SEG(seg)					\
	do {							\
		__vmwrite(GUEST_##seg##_SELECTOR, 0);		\
		__vmwrite(GUEST_##seg##_BASE, 0);		\
		__vmwrite(GUEST_##seg##_LIMIT, 0xFFFF);		\
		__vmwrite(GUEST_##seg##_AR_BYTES, 0x93);	\
	} while (0)

	VMX_RESET_DATA_SEG(ES);
	VMX_RESET_DATA_SEG(SS);
	VMX_RESET_DATA_SEG(DS);
	VMX_RESET_DATA_SEG(FS);
	VMX_RESET_DATA_SEG(GS);
#undef VMX_RESET_DATA_SEG

	/*
	 * Code segment: selector 0xF000 but base 0xFFFF0000 (the hidden
	 * base doesn't match selector << 4 until the first far jump),
	 * limit 64K, execute/read code segment, accessed, present (0x9b).
	 */
	__vmwrite(GUEST_CS_SELECTOR, 0xF000);
	__vmwrite(GUEST_CS_BASE, 0xFFFF0000UL);
	__vmwrite(GUEST_CS_LIMIT, 0xFFFF);
	__vmwrite(GUEST_CS_AR_BYTES, 0x9b);

	__vmwrite(GUEST_RIP, 0xFFF0);
	__vmwrite(GUEST_RSP, 0x0);
	__vmwrite(GUEST_RFLAGS, 0x2); /* bit 1 is reserved and always 1 */

	/* Guest IDT and GDT: base 0, limit 0xFFFF */
	__vmwrite(GUEST_IDTR_BASE, 0);
	__vmwrite(GUEST_IDTR_LIMIT, 0xFFFF);
	__vmwrite(GUEST_GDTR_BASE, 0);
	__vmwrite(GUEST_GDTR_LIMIT, 0xFFFF);

	/* LDTR: present, type LDT (0x82) */
	__vmwrite(GUEST_LDTR_SELECTOR, 0);
	__vmwrite(GUEST_LDTR_BASE, 0);
	__vmwrite(GUEST_LDTR_LIMIT, 0xFFFF);
	__vmwrite(GUEST_LDTR_AR_BYTES, 0x82);

	/* TR: present, busy 32-bit TSS (0x8b) as VM entry requires */
	__vmwrite(GUEST_TR_SELECTOR, 0);
	__vmwrite(GUEST_TR_BASE, 0);
	__vmwrite(GUEST_TR_LIMIT, 0xFFFF);
	__vmwrite(GUEST_TR_AR_BYTES, 0x8b);

	/* Guest private MSRs switched through the VMCS */
	__vmwrite(GUEST_IA32_EFER, 0);
	__vmwrite(GUEST_IA32_PAT, MSR_IA32_CR_PAT_RESET);
	__vmwrite(GUEST_SYSENTER_CS, 0);
	__vmwrite(GUEST_SYSENTER_EIP, 0);
	__vmwrite(GUEST_SYSENTER_ESP, 0);
	__vmwrite(GUEST_IA32_DEBUGCTL, 0);
	__vmwrite(GUEST_DR7, 0x00000400);

	__vmwrite(GUEST_INTERRUPTIBILITY_INFO, 0);
	__vmwrite(GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
	__vmwrite(GUEST_PENDING_DBG_EXCEPTIONS, 0);
	__vmwrite(VMCS_LINK_POINTER, ~0UL);

	/*
	 * No guest exceptions are intercepted. With EPT the guest handles
	 * all of its page faults itself and everything else is the
	 * guest's business as well.
	 */
	__vmwrite(EXCEPTION_BITMAP, 0);
	__vmwrite(PAGE_FAULT_ERROR_CODE_MASK, 0);
	__vmwrite(PAGE_FAULT_ERROR_CODE_MATCH, 0);
	__vmwrite(CR3_TARGET_COUNT, 0);

	/* Nothing to inject */
	__vmwrite(VM_ENTRY_INTR_INFO_FIELD, 0);

	/* No TSC offset: guest TSC == host TSC */
	__vmwrite(TSC_OFFSET, 0);

	/*
	 * EDX holds the processor signature after reset. Firmware uses it
	 * to identify the CPU family/model/stepping.
	 */
	memset(context->g_regs, 0, sizeof(context->g_regs));
	{
		u32 a, b, c, d;
		cpuid(1, &a, &b, &c, &d);
		context->g_regs[GUEST_REGS_RDX] = a;
	}

	context->g_cr0 = context->vmx_cr0_shadow;
	context->g_cr1 = context->g_cr2 = context->g_cr3 = 0;
	context->g_cr4 = 0;
	context->g_cr8 = 0;
	context->g_efer = 0;
}

static void __unused vmx_dump_sel(char *name, u32 selector)
{
	u32 sel, attr, limit;
	u64 base;
	sel = vmr(selector);
	attr = vmr(selector + (GUEST_ES_AR_BYTES - GUEST_ES_SELECTOR));
	limit = vmr(selector + (GUEST_ES_LIMIT - GUEST_ES_SELECTOR));
	base = vmr(selector + (GUEST_ES_BASE - GUEST_ES_SELECTOR));
	vmm_printf("%s: sel=0x%"PRIx32", attr=0x%"PRIx32
		   ", limit=0x%"PRIx32", base=0x%"PRIx64"\n",
		   name, sel, attr, limit, base);
}

static void __unused vmx_dump_sel2(char *name, u32 lim)
{
	u32 limit;
	u64 base;
	limit = vmr(lim);
	base = vmr(lim + (GUEST_GDTR_BASE - GUEST_GDTR_LIMIT));
	vmm_printf("%s:                           "
		   "limit=0x%"PRIx32", base=0x%"PRIx64"\n",
		   name, limit, base);
}

void vmcs_dump(struct vcpu_hw_context *context)
{
	unsigned long long x;

	vmm_printf("*** Guest State ***\n");
	vmm_printf("CR0: actual=0x%016llx, shadow=0x%016llx, gh_mask=%016llx\n",
		   (unsigned long long)vmr(GUEST_CR0),
		   (unsigned long long)vmr(CR0_READ_SHADOW),
		   (unsigned long long)vmr(CR0_GUEST_HOST_MASK));
	vmm_printf("CR4: actual=0x%016llx, shadow=0x%016llx, gh_mask=%016llx\n",
		   (unsigned long long)vmr(GUEST_CR4),
		   (unsigned long long)vmr(CR4_READ_SHADOW),
		   (unsigned long long)vmr(CR4_GUEST_HOST_MASK));
	vmm_printf("CR3: actual=0x%016llx, target_count=%d\n",
		   (unsigned long long)vmr(GUEST_CR3),
		   (int)vmr(CR3_TARGET_COUNT));
	vmm_printf("     target0=%016llx, target1=%016llx\n",
		   (unsigned long long)vmr(CR3_TARGET_VALUE0),
		   (unsigned long long)vmr(CR3_TARGET_VALUE1));
	vmm_printf("     target2=%016llx, target3=%016llx\n",
		   (unsigned long long)vmr(CR3_TARGET_VALUE2),
		   (unsigned long long)vmr(CR3_TARGET_VALUE3));
	vmm_printf("RSP = 0x%016llx, RIP = 0x%016llx\n",
		   (unsigned long long)vmr(GUEST_RSP),
		   (unsigned long long)vmr(GUEST_RIP));
	vmm_printf("RFLAGS=0x%016llx DR7 = 0x%016llx\n",
		   (unsigned long long)vmr(GUEST_RFLAGS),
		   (unsigned long long)vmr(GUEST_DR7));
	vmm_printf("Sysenter RSP=%016llx CS:RIP=%04x:%016llx\n",
		   (unsigned long long)vmr(GUEST_SYSENTER_ESP),
		   (int)vmr(GUEST_SYSENTER_CS),
		   (unsigned long long)vmr(GUEST_SYSENTER_EIP));
	vmx_dump_sel("CS", GUEST_CS_SELECTOR);
	vmx_dump_sel("DS", GUEST_DS_SELECTOR);
	vmx_dump_sel("SS", GUEST_SS_SELECTOR);
	vmx_dump_sel("ES", GUEST_ES_SELECTOR);
	vmx_dump_sel("FS", GUEST_FS_SELECTOR);
	vmx_dump_sel("GS", GUEST_GS_SELECTOR);
	vmx_dump_sel2("GDTR", GUEST_GDTR_LIMIT);
	vmx_dump_sel("LDTR", GUEST_LDTR_SELECTOR);
	vmx_dump_sel2("IDTR", GUEST_IDTR_LIMIT);
	vmx_dump_sel("TR", GUEST_TR_SELECTOR);
	vmm_printf("Fixed CR0: Fixed0:%llx Fixed1: %llx\n",
		   (unsigned long long)vmx_cr0_fixed0,
		   (unsigned long long)vmx_cr0_fixed1);
	vmm_printf("Fixed CR4: Fixed0:%llx Fixed1: %llx\n",
		   (unsigned long long)vmx_cr4_fixed0,
		   (unsigned long long)vmx_cr4_fixed1);
	vmm_printf("Exit Reason=%08x Exit Qualification=%08x\n",
		   (u32)vmr(VM_EXIT_REASON),
		   (u32)vmr(EXIT_QUALIFICATION));
	vmm_printf("Guest PAT = 0x%08x%08x\n",
		   (u32)vmr(GUEST_IA32_PAT_HIGH), (u32)vmr(GUEST_IA32_PAT));
	x  = (unsigned long long)vmr(TSC_OFFSET_HIGH) << 32;
	x |= (u32)vmr(TSC_OFFSET);
	vmm_printf("TSC Offset = %016llx\n", x);
	x  = (unsigned long long)vmr(GUEST_IA32_DEBUGCTL_HIGH) << 32;
	x |= (u32)vmr(GUEST_IA32_DEBUGCTL);
	vmm_printf("DebugCtl=%016llx DebugExceptions=%016llx\n", x,
		   (unsigned long long)vmr(GUEST_PENDING_DBG_EXCEPTIONS));
	vmm_printf("Interruptibility=%04x ActivityState=%04x\n",
		   (int)vmr(GUEST_INTERRUPTIBILITY_INFO),
		   (int)vmr(GUEST_ACTIVITY_STATE));
	vmm_printf("VMENTRY Controls: 0x%08x, VMEXIT Controls: 0x%08x\n",
		   (u32)vmr(VM_ENTRY_CONTROLS), (u32)vmr(VM_EXIT_CONTROLS));
	vmm_printf("*** Host State ***\n");
	vmm_printf("RSP = 0x%016llx  RIP = 0x%016llx\n",
		   (unsigned long long)vmr(HOST_RSP),
		   (unsigned long long)vmr(HOST_RIP));
	vmm_printf("CS=%04x DS=%04x ES=%04x FS=%04x GS=%04x SS=%04x TR=%04x\n",
		   (u16)vmr(HOST_CS_SELECTOR),
		   (u16)vmr(HOST_DS_SELECTOR),
		   (u16)vmr(HOST_ES_SELECTOR),
		   (u16)vmr(HOST_FS_SELECTOR),
		   (u16)vmr(HOST_GS_SELECTOR),
		   (u16)vmr(HOST_SS_SELECTOR),
		   (u16)vmr(HOST_TR_SELECTOR));
	vmm_printf("FSBase=%016llx GSBase=%016llx TRBase=%016llx\n",
		   (unsigned long long)vmr(HOST_FS_BASE),
		   (unsigned long long)vmr(HOST_GS_BASE),
		   (unsigned long long)vmr(HOST_TR_BASE));
	vmm_printf("GDTBase=%016llx IDTBase=%016llx\n",
		   (unsigned long long)vmr(HOST_GDTR_BASE),
		   (unsigned long long)vmr(HOST_IDTR_BASE));
	vmm_printf("CR0=%016llx CR3=%016llx CR4=%016llx\n",
		   (unsigned long long)vmr(HOST_CR0),
		   (unsigned long long)vmr(HOST_CR3),
		   (unsigned long long)vmr(HOST_CR4));
	vmm_printf("Sysenter RSP=%016llx CS:RIP=%04x:%016llx\n",
		   (unsigned long long)vmr(HOST_IA32_SYSENTER_ESP),
		   (int)vmr(HOST_IA32_SYSENTER_CS),
		   (unsigned long long)vmr(HOST_IA32_SYSENTER_EIP));
	vmm_printf("Host PAT = 0x%08x%08x\n",
		   (u32)vmr(HOST_IA32_PAT_HIGH), (u32)vmr(HOST_IA32_PAT));

	vmm_printf("*** Control State ***\n");
	vmm_printf("PinBased=%08x CPUBased=%08x SecondaryExec=%08x\n",
		   (u32)vmr(PIN_BASED_VM_EXEC_CONTROL),
		   (u32)vmr(CPU_BASED_VM_EXEC_CONTROL),
		   (u32)vmr(SECONDARY_VM_EXEC_CONTROL));
	vmm_printf("EntryControls=%08x ExitControls=%08x\n",
		   (u32)vmr(VM_ENTRY_CONTROLS),
		   (u32)vmr(VM_EXIT_CONTROLS));
	vmm_printf("ExceptionBitmap=%08x\n",
		   (u32)vmr(EXCEPTION_BITMAP));
	vmm_printf("VMEntry: intr_info=%08x errcode=%08x ilen=%08x\n",
		   (u32)vmr(VM_ENTRY_INTR_INFO_FIELD),
		   (u32)vmr(VM_ENTRY_EXCEPTION_ERROR_CODE),
		   (u32)vmr(VM_ENTRY_INSTRUCTION_LEN));
	vmm_printf("VMExit: intr_info=%08x errcode=%08x ilen=%08x\n",
		   (u32)vmr(VM_EXIT_INTR_INFO),
		   (u32)vmr(VM_EXIT_INTR_ERROR_CODE),
		   (u32)vmr(VM_ENTRY_INSTRUCTION_LEN));
	vmm_printf("        reason=%08x qualification=%08x\n",
		   (u32)vmr(VM_EXIT_REASON),
		   (u32)vmr(EXIT_QUALIFICATION));
	vmm_printf("IDTVectoring: info=%08x errcode=%08x\n",
		   (u32)vmr(IDT_VECTORING_INFO_FIELD),
		   (u32)vmr(IDT_VECTORING_ERROR_CODE));
	vmm_printf("TPR Threshold = 0x%02x\n",
		   (u32)vmr(TPR_THRESHOLD));
	vmm_printf("EPT pointer = 0x%08x%08x\n",
		   (u32)vmr(EPT_POINTER_HIGH), (u32)vmr(EPT_POINTER));
	vmm_printf("Virtual processor ID = 0x%04x\n",
		   (u32)vmr(VIRTUAL_PROCESSOR_ID));

	vmm_printf("*** DEFAULT CONTROL SETTINGS ***\n");
	vmm_printf("pin-based default0: 0x%x default1: 0x%x\n",
		   vmx_pin_based_exec_default0, vmx_pin_based_exec_default1);
	vmm_printf("cpu-based default0: 0x%x default1: 0x%x\n",
		   vmx_cpu_based_exec_default0, vmx_cpu_based_exec_default1);
	vmm_printf("secondary-exec default0: 0x%x default1: 0x%x\n",
		   vmx_secondary_exec_default0, vmx_secondary_exec_default1);
	vmm_printf("vmexit default0: 0x%x default1: 0x%x\n",
		   vmx_vmexit_default0, vmx_vmexit_default1);
	vmm_printf("vmentry default0: 0x%x default1: 0x%x\n",
		   vmx_vmentry_default0, vmx_vmentry_default1);
}
