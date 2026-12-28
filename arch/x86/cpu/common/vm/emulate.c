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
 * @file emulate.c
 * @author Himanshu Chauhan (himanshu@thechauhan.dev)
 * @brief Guest memory access, port I/O and MMIO instruction emulation.
 *
 * This is shared by Intel VMX and AMD SVM. The guest state it needs is
 * provided by the backend (see struct x86_guest_state).
 *
 * With EPT/NPT, guest RAM is mapped directly and the guest runs
 * natively. Accesses to emulated device memory (MMIO) are left unmapped
 * in the nested page table so that they cause a nested page fault. The
 * VM exit tells us the guest physical address, but not what the
 * instruction wanted to do.
 * For that we fetch the instruction from the guest, decode it, perform
 * the access on the device emulator and update the guest registers.
 *
 * Only the MOV family is decoded. That is what drivers use for MMIO
 * (readl()/writel() and friends compile to plain MOVs).
 */

#include <vmm_error.h>
#include <vmm_types.h>
#include <vmm_stdio.h>
#include <vmm_devemu.h>
#include <vmm_guest_aspace.h>
#include <vmm_host_aspace.h>
#include <libs/stringlib.h>
#include <processor_flags.h>
#include <cpu_msr.h>
#include <cpu_vm.h>
#include <vm/emulate.h>
#include <x86_debug_log.h>

DEFINE_X86_DEBUG_LOG_SUBSYS_LEVEL(x86_emulate, X86_DEBUG_LOG_LVL_INFO);

/* Paging structure entry bits */
#define PTE_PRESENT		(1ULL << 0)
#define PTE_PSE			(1ULL << 7)
/* Physical address bits 51:12 of a 64-bit (PAE/IA-32e) paging entry */
#define PTE_ADDR_MASK		0x000ffffffffff000ULL

static inline void get_state(struct vcpu_hw_context *context,
			     struct x86_guest_state *st)
{
	context->get_guest_state(context, st);
}

u64 x86_get_gpr(struct vcpu_hw_context *context, int reg)
{
	struct x86_guest_state st;

	if (reg == GUEST_REGS_RSP) {
		get_state(context, &st);
		return st.rsp;
	}

	return context->g_regs[reg];
}

void x86_set_gpr(struct vcpu_hw_context *context, int reg, u64 val)
{
	if (reg == GUEST_REGS_RSP)
		context->set_guest_rsp(context, val);
	else
		context->g_regs[reg] = val;
}

static inline bool state_in_long_mode(struct x86_guest_state *st)
{
	return (st->efer & EFER_LMA) && st->cs_l;
}

bool x86_guest_in_long_mode(struct vcpu_hw_context *context)
{
	struct x86_guest_state st;

	get_state(context, &st);

	return state_in_long_mode(&st);
}

/* Read one paging structure entry of @size bytes from guest memory. */
static int read_guest_pte(struct vcpu_hw_context *context,
			  physical_addr_t addr, u64 *pte, u32 size)
{
	struct vmm_guest *guest = x86_vcpu_hw_context_guest(context);

	*pte = 0;
	if (vmm_guest_memory_read(guest, addr, pte, size, TRUE) != size)
		return VMM_EFAIL;

	return VMM_OK;
}

/**
 * x86_gva_to_gpa - translate a guest linear address
 * @context: vCPU context
 * @gva:     guest linear address (segment base already added)
 * @gpa:     returned guest physical address
 *
 * Walks the guest's page tables in whichever mode the guest currently
 * runs: no paging, 32-bit paging (with 4MB PSE pages), PAE paging or
 * 4/5-level IA-32e paging. Access rights are not checked since this is
 * only used on behalf of instructions that the processor has already
 * validated.
 */
static int state_gva_to_gpa(struct vcpu_hw_context *context,
			    struct x86_guest_state *st, u64 gva,
			    physical_addr_t *gpa)
{
	u64 cr0 = st->cr0;
	u64 cr4 = st->cr4;
	u64 cr3 = st->cr3;
	u64 efer = st->efer;
	u64 table, pte;
	int level, shift;

	/* No paging: linear == physical (32-bit wide) */
	if (!(cr0 & X86_CR0_PG)) {
		*gpa = gva & 0xffffffffULL;
		return VMM_OK;
	}

	if (efer & EFER_LMA) {
		/* IA-32e paging: 4 levels (5 with LA57), 9 bits per level */
		level = (cr4 & X86_CR4_LA57) ? 5 : 4;
		table = cr3 & PTE_ADDR_MASK;

		for (; level > 0; level--) {
			shift = 12 + 9 * (level - 1);
			if (read_guest_pte(context,
					   table + ((gva >> shift) & 0x1ff) * 8,
					   &pte, 8))
				return VMM_EFAIL;
			if (!(pte & PTE_PRESENT))
				return VMM_ENOENT;
			/* 1GB (level 3) or 2MB (level 2) large page */
			if ((level == 3 || level == 2) && (pte & PTE_PSE)) {
				u64 mask = (1ULL << shift) - 1;
				*gpa = ((pte & PTE_ADDR_MASK) & ~mask)
					| (gva & mask);
				return VMM_OK;
			}
			table = pte & PTE_ADDR_MASK;
		}
		*gpa = table | (gva & 0xfff);
		return VMM_OK;
	}

	if (cr4 & X86_CR4_PAE) {
		/* PAE paging: the backend provides the four PDPTEs */
		pte = st->pdpte[(gva >> 30) & 0x3];
		if (!(pte & PTE_PRESENT))
			return VMM_ENOENT;

		table = pte & PTE_ADDR_MASK;
		if (read_guest_pte(context, table + ((gva >> 21) & 0x1ff) * 8,
				   &pte, 8))
			return VMM_EFAIL;
		if (!(pte & PTE_PRESENT))
			return VMM_ENOENT;
		if (pte & PTE_PSE) {
			*gpa = (pte & PTE_ADDR_MASK & ~0x1fffffULL)
				| (gva & 0x1fffff);
			return VMM_OK;
		}

		table = pte & PTE_ADDR_MASK;
		if (read_guest_pte(context, table + ((gva >> 12) & 0x1ff) * 8,
				   &pte, 8))
			return VMM_EFAIL;
		if (!(pte & PTE_PRESENT))
			return VMM_ENOENT;
		*gpa = (pte & PTE_ADDR_MASK) | (gva & 0xfff);
		return VMM_OK;
	}

	/* Legacy 32-bit paging: 10/10/12 split, optional 4MB pages */
	table = cr3 & 0xfffff000ULL;
	if (read_guest_pte(context, table + ((gva >> 22) & 0x3ff) * 4,
			   &pte, 4))
		return VMM_EFAIL;
	if (!(pte & PTE_PRESENT))
		return VMM_ENOENT;
	if ((pte & PTE_PSE) && (cr4 & X86_CR4_PSE)) {
		/* PSE-36: bits 20:13 of the PDE are address bits 39:32 */
		*gpa = (pte & 0xffc00000ULL) | ((pte & 0x1fe000ULL) << 19)
			| (gva & 0x3fffff);
		return VMM_OK;
	}

	table = pte & 0xfffff000ULL;
	if (read_guest_pte(context, table + ((gva >> 12) & 0x3ff) * 4,
			   &pte, 4))
		return VMM_EFAIL;
	if (!(pte & PTE_PRESENT))
		return VMM_ENOENT;
	*gpa = (pte & 0xfffff000ULL) | (gva & 0xfff);

	return VMM_OK;
}

int x86_gva_to_gpa(struct vcpu_hw_context *context, u64 gva,
		   physical_addr_t *gpa)
{
	struct x86_guest_state st;

	get_state(context, &st);

	return state_gva_to_gpa(context, &st, gva, gpa);
}

/*
 * Copy between hypervisor buffer and guest linear address space. The
 * range is split at page boundaries since consecutive linear pages
 * need not be physically contiguous.
 */
static int access_guest_linear(struct vcpu_hw_context *context, u64 gva,
			       void *buf, u32 len, bool write)
{
	struct vmm_guest *guest = x86_vcpu_hw_context_guest(context);
	struct x86_guest_state st;
	physical_addr_t gpa;
	u32 chunk, done;
	u8 *p = buf;

	get_state(context, &st);

	while (len) {
		chunk = VMM_PAGE_SIZE - (gva & (VMM_PAGE_SIZE - 1));
		if (chunk > len)
			chunk = len;

		if (state_gva_to_gpa(context, &st, gva, &gpa) != VMM_OK)
			return VMM_EFAIL;

		if (write)
			done = vmm_guest_memory_write(guest, gpa, p, chunk,
						      TRUE);
		else
			done = vmm_guest_memory_read(guest, gpa, p, chunk,
						     TRUE);
		if (done != chunk)
			return VMM_EFAIL;

		gva += chunk;
		p += chunk;
		len -= chunk;
	}

	return VMM_OK;
}

int x86_read_guest_linear(struct vcpu_hw_context *context, u64 gva,
			  void *buf, u32 len)
{
	return access_guest_linear(context, gva, buf, len, FALSE);
}

int x86_write_guest_linear(struct vcpu_hw_context *context, u64 gva,
			   const void *buf, u32 len)
{
	return access_guest_linear(context, gva, (void *)buf, len, TRUE);
}

/*
 * ---------------------------------------------------------------------
 * MMIO instruction decoder
 * ---------------------------------------------------------------------
 */

/* Kind of MMIO access performed by the decoded instruction */
enum mmio_op {
	MMIO_OP_LOAD,		/* reg <- mem (MOV, MOVZX, MOVSX) */
	MMIO_OP_STORE_REG,	/* mem <- reg */
	MMIO_OP_STORE_IMM,	/* mem <- immediate */
};

struct mmio_insn {
	enum mmio_op op;
	u32 len;		/* total instruction length in bytes */
	u32 mem_size;		/* bytes accessed in memory */
	u32 reg_size;		/* bytes of register operand (for loads) */
	int reg;		/* register operand number */
	bool byte_high;		/* reg is AH/CH/DH/BH */
	bool sign_extend;	/* MOVSX */
	u64 imm;		/* immediate for MMIO_OP_STORE_IMM */
};

/*
 * Compute the number of bytes taken by the ModRM byte together with
 * the SIB byte and displacement that follow it.
 */
static u32 modrm_length(const u8 *p, u32 addr_size)
{
	u8 modrm = p[0];
	u8 mod = modrm >> 6, rm = modrm & 7;
	u32 len = 1;

	if (mod == 3)
		return len;

	if (addr_size == 2) {
		/* 16-bit addressing has no SIB byte */
		if (mod == 0 && rm == 6)
			len += 2;
		else if (mod == 1)
			len += 1;
		else if (mod == 2)
			len += 2;
		return len;
	}

	/* 32/64-bit addressing */
	if (rm == 4) {
		/* SIB byte; base == 5 with mod == 0 means disp32 */
		len += 1;
		if (mod == 0 && (p[1] & 7) == 5)
			len += 4;
	} else if (mod == 0 && rm == 5) {
		/* disp32 (RIP relative in 64-bit mode) */
		len += 4;
	}

	if (mod == 1)
		len += 1;
	else if (mod == 2)
		len += 4;

	return len;
}

/**
 * decode_mmio_insn - decode the MOV family of instructions
 *
 * Returns VMM_OK and fills @insn, VMM_ENOTSUPP for anything else.
 */
static int decode_mmio_insn(struct x86_guest_state *st, const u8 *code,
			    u32 code_len, struct mmio_insn *insn)
{
	bool long_mode = state_in_long_mode(st);
	bool cs_d = st->cs_db;
	u32 op_size, addr_size, i = 0;
	bool opsize_override = FALSE, addrsize_override = FALSE;
	u8 rex = 0, opc, modrm;

	memset(insn, 0, sizeof(*insn));

	/* Legacy prefixes (segment overrides don't matter: we know GPA) */
	for (; i < code_len; i++) {
		switch (code[i]) {
		case 0x66:
			opsize_override = TRUE;
			continue;
		case 0x67:
			addrsize_override = TRUE;
			continue;
		case 0x26: case 0x2e: case 0x36: case 0x3e:
		case 0x64: case 0x65: case 0xf0: case 0xf2: case 0xf3:
			continue;
		}
		break;
	}

	/* REX prefix must immediately precede the opcode (64-bit only) */
	if (long_mode && i < code_len && (code[i] & 0xf0) == 0x40)
		rex = code[i++];

	if (i >= code_len)
		return VMM_ENOTSUPP;

	/* Operand and address size for the current code segment */
	if (long_mode) {
		op_size = (rex & 0x8) ? 8 : (opsize_override ? 2 : 4);
		addr_size = addrsize_override ? 4 : 8;
	} else {
		op_size = (cs_d ^ opsize_override) ? 4 : 2;
		addr_size = (cs_d ^ addrsize_override) ? 4 : 2;
	}

	opc = code[i++];

	/* MOV AL/eAX <-> moffs: the offset is address-size wide */
	if (opc >= 0xa0 && opc <= 0xa3) {
		insn->reg = GUEST_REGS_RAX;
		insn->mem_size = (opc & 1) ? op_size : 1;
		insn->reg_size = insn->mem_size;
		insn->op = (opc & 2) ? MMIO_OP_STORE_REG : MMIO_OP_LOAD;
		insn->len = i + addr_size;
		return VMM_OK;
	}

	if (opc == 0x0f) {
		/* MOVZX / MOVSX r, r/m8 or r/m16 */
		if (i >= code_len)
			return VMM_ENOTSUPP;
		opc = code[i++];
		switch (opc) {
		case 0xb6: case 0xb7: case 0xbe: case 0xbf:
			break;
		default:
			return VMM_ENOTSUPP;
		}
		modrm = code[i];
		insn->op = MMIO_OP_LOAD;
		insn->mem_size = (opc & 1) ? 2 : 1;
		insn->reg_size = op_size;
		insn->sign_extend = (opc >= 0xbe);
		insn->reg = ((modrm >> 3) & 7) | ((rex & 0x4) ? 8 : 0);
		insn->len = i + modrm_length(&code[i], addr_size);
		return VMM_OK;
	}

	switch (opc) {
	case 0x88: /* MOV r/m8, r8 */
	case 0x89: /* MOV r/m, r */
	case 0x8a: /* MOV r8, r/m8 */
	case 0x8b: /* MOV r, r/m */
		modrm = code[i];
		insn->op = (opc & 2) ? MMIO_OP_LOAD : MMIO_OP_STORE_REG;
		insn->mem_size = (opc & 1) ? op_size : 1;
		insn->reg_size = insn->mem_size;
		insn->reg = ((modrm >> 3) & 7) | ((rex & 0x4) ? 8 : 0);
		/* Without REX, byte registers 4-7 are AH, CH, DH, BH */
		if (insn->mem_size == 1 && !rex && insn->reg >= 4) {
			insn->reg -= 4;
			insn->byte_high = TRUE;
		}
		insn->len = i + modrm_length(&code[i], addr_size);
		return VMM_OK;

	case 0xc6: /* MOV r/m8, imm8 */
	case 0xc7: /* MOV r/m, imm16/32 (sign extended to 64) */
		modrm = code[i];
		if ((modrm >> 3) & 7)
			return VMM_ENOTSUPP;
		insn->op = MMIO_OP_STORE_IMM;
		insn->mem_size = (opc & 1) ? op_size : 1;
		i += modrm_length(&code[i], addr_size);
		{
			u32 imm_size = insn->mem_size > 4 ? 4 : insn->mem_size;
			s64 imm = 0;

			if (i + imm_size > code_len)
				return VMM_ENOTSUPP;
			switch (imm_size) {
			case 1: imm = *(s8 *)&code[i]; break;
			case 2: imm = *(s16 *)&code[i]; break;
			case 4: imm = *(s32 *)&code[i]; break;
			}
			insn->imm = (u64)imm;
			insn->len = i + imm_size;
		}
		return VMM_OK;
	}

	return VMM_ENOTSUPP;
}

/* Merge @val of @size bytes into a register following x86 rules. */
static void write_reg_sized(struct vcpu_hw_context *context, int reg,
			    bool byte_high, u32 size, u64 val)
{
	u64 old = x86_get_gpr(context, reg);

	switch (size) {
	case 1:
		if (byte_high)
			val = (old & ~0xff00ULL) | ((val & 0xff) << 8);
		else
			val = (old & ~0xffULL) | (val & 0xff);
		break;
	case 2:
		val = (old & ~0xffffULL) | (val & 0xffff);
		break;
	case 4:
		/* 32-bit destination zero extends to 64 bits */
		val &= 0xffffffffULL;
		break;
	}

	x86_set_gpr(context, reg, val);
}

/**
 * x86_emulate_mmio - emulate the instruction that faulted on MMIO
 * @context: vCPU context
 * @gpa:     guest physical address reported by the nested page fault
 *
 * Accesses that hit no device behave like an empty bus: reads return
 * all ones, writes are dropped.
 */
int x86_emulate_mmio(struct vcpu_hw_context *context, physical_addr_t gpa)
{
	struct vmm_vcpu *vcpu = context->assoc_vcpu;
	struct x86_guest_state st;
	struct mmio_insn insn;
	u64 rip, lin;
	u8 code[15];
	u64 val = 0;
	bool has_dev;
	int rc, i;

	get_state(context, &st);
	rip = st.rip;
	lin = st.cs_base + rip;
	if (!state_in_long_mode(&st))
		lin &= 0xffffffffULL;

	/* x86 instructions are at most 15 bytes long */
	memset(code, 0, sizeof(code));
	if (x86_read_guest_linear(context, lin, code, sizeof(code))) {
		/* Instruction may end right before an unmapped page */
		for (i = 0; i < (int)sizeof(code); i++)
			if (x86_read_guest_linear(context, lin + i,
						  &code[i], 1))
				break;
		if (!i) {
			X86_DEBUG_LOG(x86_emulate, LVL_ERR,
				      "Can't fetch instruction at 0x%"PRIx64"\n",
				      lin);
			return VMM_EFAIL;
		}
	}

	rc = decode_mmio_insn(&st, code, sizeof(code), &insn);
	if (rc != VMM_OK) {
		vmm_printf("%s: unsupported MMIO instruction at RIP 0x%"PRIx64
			   " (GPA 0x%"PRIPADDR"): %02x %02x %02x %02x %02x "
			   "%02x %02x %02x\n", vcpu->name, rip, gpa,
			   code[0], code[1], code[2], code[3], code[4],
			   code[5], code[6], code[7]);
		return rc;
	}

	/*
	 * The device emulation core halts the vCPU on accesses that hit
	 * no device. On a PC unpopulated address space is legal and
	 * reads as all ones, so check for a device first.
	 */
	has_dev = vmm_guest_find_region(vcpu->guest, gpa,
					VMM_REGION_VIRTUAL | VMM_REGION_MEMORY,
					FALSE) != NULL;

	switch (insn.op) {
	case MMIO_OP_LOAD:
		if (!has_dev ||
		    vmm_devemu_emulate_read(vcpu, gpa, &val, insn.mem_size,
					    VMM_DEVEMU_NATIVE_ENDIAN) != VMM_OK)
			val = ~0ULL;

		/* Zero or sign extend memory value to register size */
		if (insn.mem_size < 8) {
			u64 mask = (1ULL << (insn.mem_size * 8)) - 1;

			val &= mask;
			if (insn.sign_extend &&
			    (val & (1ULL << (insn.mem_size * 8 - 1))))
				val |= ~mask;
		}
		write_reg_sized(context, insn.reg, insn.byte_high,
				insn.reg_size, val);
		break;

	case MMIO_OP_STORE_REG:
		val = x86_get_gpr(context, insn.reg);
		if (insn.byte_high)
			val >>= 8;
		if (has_dev)
			vmm_devemu_emulate_write(vcpu, gpa, &val,
						 insn.mem_size,
						 VMM_DEVEMU_NATIVE_ENDIAN);
		break;

	case MMIO_OP_STORE_IMM:
		val = insn.imm;
		if (has_dev)
			vmm_devemu_emulate_write(vcpu, gpa, &val,
						 insn.mem_size,
						 VMM_DEVEMU_NATIVE_ENDIAN);
		break;
	}

	/* Retire the instruction */
	context->set_guest_rip(context, rip + insn.len);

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
static void debugcon_putc(struct vcpu_hw_context *context, char ch)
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
static bool port_has_device(struct vcpu_hw_context *context, u32 port)
{
	return vmm_guest_find_region(context->assoc_vcpu->guest, port,
				     VMM_REGION_VIRTUAL | VMM_REGION_IO,
				     FALSE) != NULL;
}

u32 x86_guest_port_read(struct vcpu_hw_context *context, u32 port,
			u32 size)
{
	u32 val = 0;

	/*
	 * QEMU's debugcon reads back 0xe9. Firmware (SeaBIOS) checks this
	 * to decide whether to emit its debug log on the port.
	 */
	if (port == DEBUGCON_PORT && !port_has_device(context, port))
		return DEBUGCON_READBACK;

	if (!port_has_device(context, port) ||
	    vmm_devemu_emulate_ioread(context->assoc_vcpu, port, &val, size,
				      VMM_DEVEMU_NATIVE_ENDIAN) != VMM_OK)
		val = 0xffffffff;

	return val;
}

void x86_guest_port_write(struct vcpu_hw_context *context, u32 port,
			  u32 size, u32 val)
{
	if (port_has_device(context, port)) {
		vmm_devemu_emulate_iowrite(context->assoc_vcpu, port, &val,
					   size, VMM_DEVEMU_NATIVE_ENDIAN);
		return;
	}

	if (port == DEBUGCON_PORT)
		debugcon_putc(context, (char)val);
	/* POST codes and writes to absent devices are dropped */
}

int x86_guest_string_io(struct vcpu_hw_context *context, u32 port,
			u32 size, bool in, bool rep, u64 lin, u64 addr_mask)
{
	struct x86_guest_state st;
	int idx_reg = in ? GUEST_REGS_RDI : GUEST_REGS_RSI;
	u64 count, idx, rcx;
	bool df;
	u32 val;
	s64 step;

	get_state(context, &st);
	df = !!(st.rflags & X86_EFLAGS_DF);

	rcx = context->g_regs[GUEST_REGS_RCX];
	count = rep ? (rcx & addr_mask) : 1;
	step = df ? -(s64)size : (s64)size;
	idx = context->g_regs[idx_reg];

	for (; count; count--) {
		if (in) {
			val = x86_guest_port_read(context, port, size);
			if (x86_write_guest_linear(context, lin, &val, size))
				goto fault;
		} else {
			val = 0;
			if (x86_read_guest_linear(context, lin, &val, size))
				goto fault;
			x86_guest_port_write(context, port, size, val);
		}

		lin += step;
		idx = (idx & ~addr_mask) | ((idx + step) & addr_mask);
		if (rep)
			rcx = (rcx & ~addr_mask) | ((rcx - 1) & addr_mask);
	}

	context->g_regs[idx_reg] = idx;
	context->g_regs[GUEST_REGS_RCX] = rcx;

	return VMM_OK;

fault:
	/* Memory operand not reachable; commit progress and fault */
	context->g_regs[idx_reg] = idx;
	context->g_regs[GUEST_REGS_RCX] = rcx;
	vmm_printf("%s: string I/O to unmapped linear 0x%"PRIx64"\n",
		   context->assoc_vcpu->name, lin);

	return VMM_EFAIL;
}
