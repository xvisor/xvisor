/**
 * Copyright (c) 2014 Himanshu Chauhan.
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
 * @file i440fx.c
 * @author Himanshu Chauhan (hschauhan@nulltrace.org)
 * @brief i440FX PCI and Memory Controller Emulator
 */

#include <vmm_error.h>
#include <vmm_heap.h>
#include <vmm_modules.h>
#include <vmm_devtree.h>
#include <vmm_devemu.h>
#include <vmm_timer.h>
#include <vmm_types.h>
#include <vmm_mutex.h>
#include <vmm_compiler.h>
#include <vmm_notifier.h>
#include <vmm_guest_aspace.h>
#include <vio/vmm_vserial.h>
#include <libs/stringlib.h>
#include <emu/pci/pci_emu_core.h>
#include <emu/pci/pci_ids.h>

#define I440FX_EMU_IPRIORITY		(PCI_EMU_CORE_IPRIORITY + 1)

#define MODULE_DESC			"i440FX Emulator"
#define MODULE_AUTHOR			"Himanshu Chauhan"
#define MODULE_LICENSE			"GPL"
#define MODULE_IPRIORITY		I440FX_EMU_IPRIORITY
#define	MODULE_INIT			i440fx_emulator_init
#define	MODULE_EXIT			i440fx_emulator_exit

enum {
	I440FX_LOG_LVL_ERR,
	I440FX_LOG_LVL_INFO,
	I440FX_LOG_LVL_DEBUG,
	I440FX_LOG_LVL_VERBOSE
};

enum {
      I440FX_PMC_CS_VID0 = 0x0,
      I440FX_PMC_CS_VID1 = 0x1,
      I440FX_PMC_CS_DID0 = 0x2,
      I440FX_PMC_CS_DID1 = 0x3,
      I440FX_PMC_CS_PCICMD0 = 0x4,
      I440FX_PMC_CS_PCICMD1 = 0x5,
      I440FX_PMC_CS_PCISTS0 = 0x6,
      I440FX_PMC_CS_PCISTS1 = 0x7,
      I440FX_PMC_CS_RID = 0x8,
      I440FX_PMC_CS_CLASSC0 = 0x9,
      I440FX_PMC_CS_CLASSC1 = 0xa,
      I440FX_PMC_CS_CLASSC2 = 0xb,
      I440FX_PMC_CS_RES0 = 0xc,
      I440FX_PMC_CS_MLT = 0xd,
      I440FX_PMC_CS_HEADT = 0xe,
      I440FX_PMC_CS_BIST = 0xf,
      I440FX_PMC_CS_PMCCFG0 = 0x50,
      I440FX_PMC_CS_PMCCFG1 = 0x51,
      I440FX_PMC_CS_DETURBO = 0x52,
      I440FX_PMC_CS_DBC = 0x53,
      I440FX_PMC_CS_AXC = 0x54,
      I440FX_PMC_CS_DRAMR0 = 0x55,
      I440FX_PMC_CS_DRAMR1 = 0x56,
      I440FX_PMC_CS_DRAMC = 0x57,
      I440FX_PMC_CS_DRAMT = 0x58,
      I440FX_PMC_CS_PAM0 = 0x59,
      I440FX_PMC_CS_PAM1 = 0x5a,
      I440FX_PMC_CS_PAM2 = 0x5b,
      I440FX_PMC_CS_PAM3 = 0x5c,
      I440FX_PMC_CS_PAM4 = 0x5d,
      I440FX_PMC_CS_PAM5 = 0x5e,
      I440FX_PMC_CS_PAM6 = 0x5f,
      I440FX_PMC_CS_ERRCMD = 0x90,
      I440FX_PMC_CS_ERRSTS = 0x91,
      I440FX_PMC_CS_TRC = 0x93
};

static int i440fx_default_log_lvl = I440FX_LOG_LVL_VERBOSE;

#define I440FX_LOG(lvl, fmt, args...)					\
	do {								\
		if (I440FX_LOG_##lvl <= i440fx_default_log_lvl) {	\
			vmm_printf("(%s:%d) " fmt, __func__,		\
				   __LINE__, ##args);			\
		}							\
	}while(0);

typedef struct i440fx_dev_registers {
	u16 pmc_cfg;
	u8 pam_regs[7];
} i440fx_dev_registers_t;

/* Max PCI functions (including the host bridge) behind the chipset */
#define I440FX_MAX_FUNCS		32

struct i440fx_state {
	/*
	 * The host controller is embedded (and kept first) so that PCI
	 * class callbacks, which only get the class pointer, can get
	 * back to the chipset state with container_of().
	 */
	struct pci_host_controller ctrl;
	struct pci_host_controller *controller;	/* == &ctrl */
	struct vmm_mutex lock;
	struct vmm_guest *guest;
	struct vmm_devtree_node *node;
	i440fx_dev_registers_t dev_regs;
	struct vmm_notifier_block guest_aspace_client;
	vmm_spinlock_t cfg_lock;	/* protects conf_add and bar_home */
	u32 conf_add;			/* CONFIG_ADDRESS (port 0xCF8) */
	struct i440fx_bar_home {
		struct pci_class *class;
		u32 bars[6];		/* home value incl. type bits */
		u32 masks[6];		/* value read back when sizing */
	} bar_home[I440FX_MAX_FUNCS];	/* see i440fx_func_home() */
};

/* PCI configuration mechanism #1 (I/O ports 0xCF8 - 0xCFF) */
#define I440FX_CONFIG_ADDRESS		0x0	/* port offset of 0xCF8 */
#define I440FX_CONFIG_DATA		0x4	/* port offset of 0xCFC */
#define I440FX_CONF_ENABLE		0x80000000UL
#define I440FX_CONF_BUS(a)		(((a) >> 16) & 0xff)
#define I440FX_CONF_DEV(a)		(((a) >> 11) & 0x1f)
#define I440FX_CONF_FUNC(a)		(((a) >> 8) & 0x7)
#define I440FX_CONF_REG(a)		((a) & 0xfc)

/* QEMU's i440FX reports this subsystem; firmware uses it to detect QEMU */
#define I440FX_SUBSYS_VENDOR_ID		0x1af4
#define I440FX_SUBSYS_DEVICE_ID		0x1100

static inline struct i440fx_state *class_to_i440fx(struct pci_class *class)
{
	return container_of(class, struct i440fx_state, ctrl.class);
}

/*
 * Host bridge registers beyond the standard header (offset >= 0x40).
 * Only the PAM registers, which control BIOS shadowing, have state.
 * Guest RAM backs the whole BIOS area at all times so the PAM
 * settings need no further action; everything else reads as zero.
 * Called with one byte offset at a time and the class lock held.
 */
static u32 i440fx_config_read(struct pci_class *pci_class, u16 reg_offset)
{
	struct i440fx_state *s = class_to_i440fx(pci_class);

	switch (reg_offset) {
	case I440FX_PMC_CS_PAM0 ... I440FX_PMC_CS_PAM6:
		return s->dev_regs.pam_regs[reg_offset - I440FX_PMC_CS_PAM0];
	default:
		return 0;
	}
}

static int i440fx_config_write(struct pci_class *pci_class, u16 reg_offset,
			       u32 data)
{
	struct i440fx_state *s = class_to_i440fx(pci_class);

	switch (reg_offset) {
	case I440FX_PMC_CS_PAM0 ... I440FX_PMC_CS_PAM6:
		s->dev_regs.pam_regs[reg_offset - I440FX_PMC_CS_PAM0] = data;
		break;
	default:
		break;
	}

	return VMM_OK;
}

/*
 * Find the PCI function selected by CONFIG_ADDRESS. Only function 0 of
 * each device exists; the host bridge is device 0 on bus 0.
 */
static struct pci_class *i440fx_conf_target(struct i440fx_state *s,
					    u32 conf_add)
{
	struct pci_device *pdev;
	u32 bus = I440FX_CONF_BUS(conf_add);
	u32 dev = I440FX_CONF_DEV(conf_add);

	if (!(conf_add & I440FX_CONF_ENABLE) || I440FX_CONF_FUNC(conf_add))
		return NULL;

	if (bus == 0 && dev == 0)
		return &s->controller->class;

	if (pci_emu_find_pci_device(s->controller, bus, dev, &pdev) != VMM_OK)
		return NULL;

	return &pdev->class;
}

/* Read one byte of a function's configuration space */
static u8 i440fx_conf_read8(struct pci_class *class, u32 reg)
{
	u32 val;
	irq_flags_t flags;

	if (reg <= PCI_CONFIG_HEADER_END)
		return pci_emu_config_space_read(class, reg, 1) & 0xff;

	/* Device specific space; without a handler there is nothing here */
	if (!class->config_read)
		return 0;

	vmm_spin_lock_irqsave(&class->lock, flags);
	val = class->config_read(class, reg);
	vmm_spin_unlock_irqrestore(&class->lock, flags);

	return val & 0xff;
}

/*
 * Is the header field at @reg writable? Identification fields, status
 * (write-1-to-clear, nothing to clear here), BIST and the expansion ROM
 * BAR (we never provide option ROMs, so it must read back as zero) are
 * read-only.
 */
static bool i440fx_header_writable(u32 reg)
{
	switch (reg) {
	case PCI_CONFIG_COMMAND_REG_OFFS:
	case PCI_CONFIG_CACHE_LINE_OFFS:
	case PCI_CONFIG_LATENCY_TMR_OFFS:
	case PCI_CONFIG_INT_LINE_OFFS:
		return TRUE;
	default:
		return (reg >= PCI_CONFIG_BAR0_OFFS &&
			reg <= PCI_CONFIG_BAR5_OFFS);
	}
}

/*
 * Emulated devices live at the fixed addresses given in the guest DT;
 * the PCI core cannot move them. So BARs are not relocatable: a write
 * with all address bits set (BAR sizing) reads back the size mask as on
 * real hardware, while any other write puts back the BAR's original
 * ("home") value. Firmware and OSes re-read BARs after programming
 * them, so they see where the device really is.
 *
 * The PCI core only stores the DT address in a BAR. On first access to
 * a function we look up the guest region behind each BAR to learn its
 * type (I/O or memory) and size, and make the BAR read like real
 * hardware with the I/O space indicator bit set where needed.
 */
static struct i440fx_bar_home *i440fx_func_home(struct i440fx_state *s,
						struct pci_class *class)
{
	struct i440fx_bar_home *h = NULL;
	struct vmm_region *reg;
	physical_size_t size;
	u32 i, addr, type;

	for (i = 0; i < I440FX_MAX_FUNCS; i++) {
		if (s->bar_home[i].class == class || !s->bar_home[i].class) {
			h = &s->bar_home[i];
			break;
		}
	}
	if (!h || h->class)
		return h;	/* table full, or already set up */

	h->class = class;
	for (i = 0; i < 6; i++) {
		addr = class->conf_header.bars[i];
		h->bars[i] = h->masks[i] = 0;
		if (!addr)
			continue;	/* BAR not implemented */

		type = 0x1;	/* I/O space */
		reg = vmm_guest_find_region(s->guest, addr,
					    VMM_REGION_VIRTUAL | VMM_REGION_IO,
					    FALSE);
		if (!reg) {
			type = 0x0;	/* 32-bit memory space */
			reg = vmm_guest_find_region(s->guest, addr,
						    VMM_REGION_VIRTUAL |
						    VMM_REGION_MEMORY, FALSE);
		}
		if (!reg)
			continue;

		/* BAR sizes are powers of two, at least 4 (I/O) or 16 */
		size = type ? 4 : 16;
		while (size < VMM_REGION_PHYS_SIZE(reg))
			size <<= 1;

		h->bars[i] = (addr & ~(type ? 0x3 : 0xf)) | type;
		h->masks[i] = (u32)~(size - 1) | type;
		pci_emu_config_space_write(class,
					   PCI_CONFIG_BAR0_OFFS + i * 4,
					   h->bars[i]);
	}

	return h;
}

/* Returns the value to store in a BAR the guest writes @val to. */
static u32 i440fx_bar_value(struct i440fx_state *s, struct pci_class *class,
			    u32 bar, u32 cur, u32 val)
{
	struct i440fx_bar_home *h = i440fx_func_home(s, class);
	u32 addr_mask;

	if (!h)
		return cur;	/* table full: keep the BAR as it is */

	addr_mask = (h->bars[bar] & 0x1) ? 0xfffffffc : 0xfffffff0;
	if ((val & addr_mask) == addr_mask)
		return h->masks[bar];	/* sizing */

	return h->bars[bar];
}

/*
 * Write @size bytes at configuration offset @reg. The PCI core wants
 * whole fields, so partial updates of a 16/32-bit field are merged with
 * the current field value first.
 */
static void i440fx_conf_write(struct i440fx_state *s,
			      struct pci_class *class, u32 reg, u32 size,
			      u32 val)
{
	u32 field, fsize, cur, shift, mask, i;
	irq_flags_t flags;

	while (size) {
		if (reg > PCI_CONFIG_HEADER_END) {
			/* Device specific space, one byte at a time */
			if (class->config_write) {
				vmm_spin_lock_irqsave(&class->lock, flags);
				class->config_write(class, reg, val & 0xff);
				vmm_spin_unlock_irqrestore(&class->lock, flags);
			}
			reg++; size--; val >>= 8;
			continue;
		}

		/* Find the header field containing this byte */
		if (reg >= PCI_CONFIG_BAR0_OFFS &&
		    reg < PCI_CONFIG_CAP_PTR_OFFS &&
		    !(reg >= PCI_CONFIG_SUBSYS_VID &&
		      reg < PCI_CONFIG_EROM_OFFS))
			fsize = 4;		/* BARs, cardbus, ROM BAR */
		else if (reg < PCI_CONFIG_REVISION_ID_OFFS ||
			 (reg >= PCI_CONFIG_SUBSYS_VID &&
			  reg < PCI_CONFIG_EROM_OFFS))
			fsize = 2;		/* IDs, command, status */
		else
			fsize = 1;
		field = reg & ~(fsize - 1);
		shift = (reg - field) * 8;

		/* How many bytes of this access fall in this field */
		i = fsize - (reg - field);
		if (i > size)
			i = size;
		mask = (i == 4) ? 0xffffffff : ((1U << (i * 8)) - 1);

		if (i440fx_header_writable(field)) {
			cur = pci_emu_config_space_read(class, field, fsize);
			cur &= ~(mask << shift);
			cur |= (val & mask) << shift;
			if (field >= PCI_CONFIG_BAR0_OFFS &&
			    field <= PCI_CONFIG_BAR5_OFFS)
				cur = i440fx_bar_value(s, class,
					(field - PCI_CONFIG_BAR0_OFFS) / 4,
					pci_emu_config_space_read(class,
								  field, 4),
					cur);
			pci_emu_config_space_write(class, field, cur);
		}

		reg += i; size -= i;
		val = (i == 4) ? 0 : (val >> (i * 8));
	}
}

static int i440fx_reg_write(struct i440fx_state *s, u32 addr, u32 size,
			    u32 val)
{
	struct pci_class *class;
	irq_flags_t flags;
	u32 conf_add;

	if (addr < I440FX_CONFIG_DATA) {
		/* Only a dword write to 0xCF8 updates CONFIG_ADDRESS */
		if (addr == I440FX_CONFIG_ADDRESS && size == 4) {
			vmm_spin_lock_irqsave(&s->cfg_lock, flags);
			s->conf_add = val & ~0x3UL;
			vmm_spin_unlock_irqrestore(&s->cfg_lock, flags);
		}
		return VMM_OK;
	}

	vmm_spin_lock_irqsave(&s->cfg_lock, flags);
	conf_add = s->conf_add;
	class = i440fx_conf_target(s, conf_add);
	if (class)
		i440fx_conf_write(s, class, I440FX_CONF_REG(conf_add) +
				  (addr - I440FX_CONFIG_DATA), size, val);
	vmm_spin_unlock_irqrestore(&s->cfg_lock, flags);

	/* Writes to absent functions are dropped */
	return VMM_OK;
}

static int i440fx_reg_read(struct i440fx_state *s, u32 addr, u32 *dst,
			   u32 size)
{
	struct pci_class *class;
	irq_flags_t flags;
	u32 conf_add, reg, i;

	vmm_spin_lock_irqsave(&s->cfg_lock, flags);
	conf_add = s->conf_add;
	vmm_spin_unlock_irqrestore(&s->cfg_lock, flags);

	if (addr < I440FX_CONFIG_DATA) {
		*dst = (addr == I440FX_CONFIG_ADDRESS && size == 4) ?
			conf_add : 0xffffffff;
		return VMM_OK;
	}

	/* Absent functions read as all ones (master abort) */
	class = i440fx_conf_target(s, conf_add);
	if (!class) {
		*dst = 0xffffffff;
		return VMM_OK;
	}

	/* Make sure BARs carry their type bits before the first read */
	vmm_spin_lock_irqsave(&s->cfg_lock, flags);
	i440fx_func_home(s, class);
	vmm_spin_unlock_irqrestore(&s->cfg_lock, flags);

	reg = I440FX_CONF_REG(conf_add) + (addr - I440FX_CONFIG_DATA);
	*dst = 0;
	for (i = 0; i < size; i++)
		*dst |= (u32)i440fx_conf_read8(class, reg + i) << (i * 8);

	return VMM_OK;
}

static int i440fx_emulator_reset(struct vmm_emudev *edev)
{
	return VMM_OK;
}

static int i440fx_emulator_read8(struct vmm_emudev *edev,
				 physical_addr_t offset,
				 u8 *dst)
{
	int rc;
	u32 regval = 0x0;

	rc = i440fx_reg_read(edev->priv, offset, &regval, 1);
	if (!rc) {
		*dst = regval & 0xFF;
	}

	return rc;
}

static int i440fx_emulator_read16(struct vmm_emudev *edev,
				  physical_addr_t offset,
				  u16 *dst)
{
	int rc;
	u32 regval = 0x0;

	rc = i440fx_reg_read(edev->priv, offset, &regval, 2);
	if (!rc) {
		*dst = regval & 0xFFFF;
	}

	return rc;
}

static int i440fx_emulator_read32(struct vmm_emudev *edev,
				  physical_addr_t offset,
				  u32 *dst)
{
	return i440fx_reg_read(edev->priv, offset, dst, 4);
}

static int i440fx_emulator_write8(struct vmm_emudev *edev,
				   physical_addr_t offset,
				   u8 src)
{
	return i440fx_reg_write(edev->priv, offset, 1, src);
}

static int i440fx_emulator_write16(struct vmm_emudev *edev,
				    physical_addr_t offset,
				    u16 src)
{
	return i440fx_reg_write(edev->priv, offset, 2, src);
}

static int i440fx_emulator_write32(struct vmm_emudev *edev,
				   physical_addr_t offset,
				   u32 src)
{
	return i440fx_reg_write(edev->priv, offset, 4, src);
}

static int i440fx_guest_aspace_notification(struct vmm_notifier_block *nb,
					    unsigned long evt, void *data)
{
	int ret = NOTIFY_DONE;
	int rc;
	struct i440fx_state *i440fx =
		container_of(nb, struct i440fx_state, guest_aspace_client);

	vmm_mutex_lock(&i440fx->lock);

	switch (evt) {
	case VMM_GUEST_ASPACE_EVENT_RESET:
		if ((rc =
		     pci_emu_register_controller(i440fx->node,
						 i440fx->guest,
						 i440fx->controller))
		    != VMM_OK) {
			I440FX_LOG(LVL_ERR,
				   "Failed to attach PCI controller.\n");
			goto _failed;
		}
		ret = NOTIFY_OK;
		break;
	default:
		break;
	}

 _failed:
	vmm_mutex_unlock(&i440fx->lock);

	return ret;
}

static int i440fx_emulator_probe(struct vmm_guest *guest,
				 struct vmm_emudev *edev,
				 const struct vmm_devtree_nodeid *eid)
{
	int rc = VMM_OK, i;
	char name[64];
	struct i440fx_state *s;
	struct pci_class *class;

	s = vmm_zalloc(sizeof(struct i440fx_state));
	if (!s) {
		I440FX_LOG(LVL_ERR, "Failed to allocate i440fx's state.\n");
		rc = VMM_EFAIL;
		goto _failed;
	}

	s->node = edev->node;
	s->guest = guest;
	s->dev_regs.pam_regs[0] = 0x33; /* BIOS read/write enable */
	s->dev_regs.pam_regs[1] = 0x0; /* no read/write */
	s->dev_regs.pam_regs[2] = 0x0;
	s->dev_regs.pam_regs[3] = 0x0;
	s->dev_regs.pam_regs[4] = 0x0;
	s->dev_regs.pam_regs[5] = 0x33;
	s->dev_regs.pam_regs[6] = 0x33; /* read/write enable to BIOS extension */
	s->controller = &s->ctrl;
	INIT_MUTEX(&s->lock);
	INIT_SPIN_LOCK(&s->cfg_lock);
	INIT_LIST_HEAD(&s->controller->head);
	INIT_LIST_HEAD(&s->controller->attached_buses);

	/* initialize class */
	class = (struct pci_class *)s->controller;
	INIT_SPIN_LOCK(&class->lock);
	class->conf_header.vendor_id = PCI_VENDOR_ID_INTEL;
	class->conf_header.device_id = PCI_DEVICE_ID_INTEL_82441;
	class->conf_header.class = PCI_BASE_CLASS_BRIDGE;
	class->conf_header.revision = 2;
	class->conf_header.subsystem_vendor_id = I440FX_SUBSYS_VENDOR_ID;
	class->conf_header.subsystem_device_id = I440FX_SUBSYS_DEVICE_ID;
	class->config_read = i440fx_config_read;
	class->config_write = i440fx_config_write;

	rc = vmm_devtree_read_u32(edev->node, "nr_buses",
				  &s->controller->nr_buses);
	if (rc) {
		I440FX_LOG(LVL_ERR, "Failed to get fifo size in guest DTS.\n");
		goto _failed;
	}

	I440FX_LOG(LVL_VERBOSE, "%s: %d busses on this controller.\n",
		   __func__, s->controller->nr_buses);

	for (i = 0; i < s->controller->nr_buses; i++) {
		if ((rc = pci_emu_attach_new_pci_bus(s->controller, i))
		    != VMM_OK) {
			I440FX_LOG(LVL_ERR, "Failed to attach PCI bus %d\n",
				   i+1);
			goto _failed;
		}
	}

	strlcpy(name, guest->name, sizeof(name));
	strlcat(name, "/", sizeof(name));
	if (strlcat(name, edev->node->name, sizeof(name)) >= sizeof(name)) {
		rc = VMM_EOVERFLOW;
		goto _failed;
	}

	edev->priv = s;

	s->guest_aspace_client.notifier_call = &i440fx_guest_aspace_notification;
	s->guest_aspace_client.priority = 0;

	vmm_guest_aspace_register_client(&s->guest_aspace_client);

	I440FX_LOG(LVL_VERBOSE, "Success.\n");

	goto _done;

 _failed:
	if (s)
		vmm_free(s);

 _done:
	return rc;
}

static int i440fx_emulator_remove(struct vmm_emudev *edev)
{
	//struct i440fx_state *s = edev->priv;

	return VMM_OK;
}

static struct vmm_devtree_nodeid i440fx_emuid_table[] = {
	{
		.type = "pci-host-controller",
		.compatible = "i440fx",
	},
	{ /* end of list */ },
};

static struct vmm_emulator i440fx_emulator = {
	.name = "i440fx_emulator",
	.match_table = i440fx_emuid_table,
	.endian = VMM_DEVEMU_LITTLE_ENDIAN,
	.probe = i440fx_emulator_probe,
	.read8 = i440fx_emulator_read8,
	.write8 = i440fx_emulator_write8,
	.read16 = i440fx_emulator_read16,
	.write16 = i440fx_emulator_write16,
	.read32 = i440fx_emulator_read32,
	.write32 = i440fx_emulator_write32,
	.reset = i440fx_emulator_reset,
	.remove = i440fx_emulator_remove,
};

static int __init i440fx_emulator_init(void)
{
	return vmm_devemu_register_emulator(&i440fx_emulator);
}

static void __exit i440fx_emulator_exit(void)
{
	vmm_devemu_unregister_emulator(&i440fx_emulator);
}

VMM_DECLARE_MODULE(MODULE_DESC,
		   MODULE_AUTHOR,
		   MODULE_LICENSE,
		   MODULE_IPRIORITY,
		   MODULE_INIT,
		   MODULE_EXIT);
