// SPDX-License-Identifier: GPL-2.0-only
/*
 * RAM Oops/Panic logger
 *
 * Copyright (C) 2010 Marco Stornelli <marco.stornelli@gmail.com>
 * Copyright (C) 2011 Kees Cook <keescook@chromium.org>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/version.h>
#include <linux/pstore.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/compiler.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/kobject.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/sysfs.h>
#include <linux/cpuhotplug.h>
#include <linux/ktime.h>
#include <linux/percpu.h>
#include <linux/sizes.h>
#include <linux/timer.h>
#include <linux/utsname.h>
#include <linux/file.h>
#include <linux/crc32.h>
#include <linux/workqueue.h>
#include <linux/blkdev.h>
#include <linux/device/class.h>
#include <linux/nmi.h>
#include <linux/sched/debug.h>
#include <linux/sched/sysctl.h>
#include <linux/kstrtox.h>
#include <linux/panic_notifier.h>

#include "internal.h"
#include "ram_internal.h"

#define RAMOOPS_KERNMSG_HDR "===="
#define MIN_MEM_SIZE 4096UL

void __init ramoops_early_init(void);

static ulong record_size = MIN_MEM_SIZE;
module_param(record_size, ulong, 0400);
MODULE_PARM_DESC(record_size,
		"size of each dump done on oops/panic");

static ulong ramoops_console_size = MIN_MEM_SIZE;
module_param_named(console_size, ramoops_console_size, ulong, 0400);
MODULE_PARM_DESC(console_size, "size of kernel console log");

static ulong ramoops_ftrace_size = MIN_MEM_SIZE;
module_param_named(ftrace_size, ramoops_ftrace_size, ulong, 0400);
MODULE_PARM_DESC(ftrace_size, "size of ftrace log");

static ulong ramoops_pmsg_size = MIN_MEM_SIZE;
module_param_named(pmsg_size, ramoops_pmsg_size, ulong, 0400);
MODULE_PARM_DESC(pmsg_size, "size of user space message log");

static unsigned long long mem_address;
module_param_hw(mem_address, ullong, other, 0400);
MODULE_PARM_DESC(mem_address,
		"start of reserved RAM used to store oops/panic logs");

static char *mem_name;
module_param_named(mem_name, mem_name, charp, 0400);
MODULE_PARM_DESC(mem_name, "name of kernel param that holds addr");

static ulong mem_size;
module_param(mem_size, ulong, 0400);
MODULE_PARM_DESC(mem_size,
		"size of reserved RAM used to store oops/panic logs");

static unsigned int mem_type;
module_param(mem_type, uint, 0400);
MODULE_PARM_DESC(mem_type,
		"memory type: 0=write-combined (default), 1=unbuffered, 2=cached");

static int ramoops_max_reason = -1;
module_param_named(max_reason, ramoops_max_reason, int, 0400);
MODULE_PARM_DESC(max_reason,
		 "maximum reason for kmsg dump (default 2: Oops and Panic) ");

static int ramoops_ecc;
module_param_named(ecc, ramoops_ecc, int, 0400);
MODULE_PARM_DESC(ramoops_ecc,
		"if non-zero, the option enables ECC support and specifies "
		"ECC buffer size in bytes (1 is a special value, means 16 "
		"bytes ECC)");

static int ramoops_dump_oops = -1;
module_param_named(dump_oops, ramoops_dump_oops, int, 0400);
MODULE_PARM_DESC(dump_oops,
		 "(deprecated: use max_reason instead) set to 1 to dump oopses & panics, 0 to only dump panics");

struct ramoops_context {
	struct persistent_ram_zone **dprzs;	/* Oops dump zones */
	struct persistent_ram_zone *cprz;	/* Console zone */
	struct persistent_ram_zone **fprzs;	/* Ftrace zones */
	struct persistent_ram_zone *mprz;	/* PMSG zone */
	phys_addr_t phys_addr;
	unsigned long size;
	unsigned int memtype;
	size_t record_size;
	size_t console_size;
	size_t ftrace_size;
	size_t pmsg_size;
	u32 flags;
	struct persistent_ram_ecc_info ecc_info;
	unsigned int max_dump_cnt;
	unsigned int dump_write_cnt;
	bool append_only;
	/* _read_cnt need clear on ramoops_pstore_open */
	unsigned int dump_read_cnt;
	unsigned int console_read_cnt;
	unsigned int max_ftrace_cnt;
	unsigned int ftrace_read_cnt;
	unsigned int pmsg_read_cnt;
	struct pstore_info pstore;
};

static struct platform_device *dummy;
static bool ramoops_registered;

static int ramoops_pstore_open(struct pstore_info *psi)
{
	struct ramoops_context *cxt = psi->data;

	cxt->dump_read_cnt = 0;
	cxt->console_read_cnt = 0;
	cxt->ftrace_read_cnt = 0;
	cxt->pmsg_read_cnt = 0;
	return 0;
}

static struct persistent_ram_zone *
ramoops_get_next_prz(struct persistent_ram_zone *przs[], int id,
		     struct pstore_record *record)
{
	struct persistent_ram_zone *prz;

	/* Give up if we never existed or have hit the end. */
	if (!przs)
		return NULL;

	prz = przs[id];
	if (!prz)
		return NULL;

	/* Update old/shadowed buffer. */
	if (prz->type == PSTORE_TYPE_DMESG)
		persistent_ram_save_old(prz);

	if (!persistent_ram_old_size(prz))
		return NULL;

	record->type = prz->type;
	record->id = id;

	return prz;
}

static int ramoops_read_kmsg_hdr(char *buffer, struct timespec64 *time,
				  bool *compressed)
{
	char data_type;
	int header_length = 0;

	if (sscanf(buffer, RAMOOPS_KERNMSG_HDR "%lld.%lu-%c\n%n",
		   (time64_t *)&time->tv_sec, &time->tv_nsec, &data_type,
		   &header_length) == 3) {
		time->tv_nsec *= 1000;
		if (data_type == 'C')
			*compressed = true;
		else
			*compressed = false;
	} else if (sscanf(buffer, RAMOOPS_KERNMSG_HDR "%lld.%lu\n%n",
			  (time64_t *)&time->tv_sec, &time->tv_nsec,
			  &header_length) == 2) {
		time->tv_nsec *= 1000;
		*compressed = false;
	} else {
		time->tv_sec = 0;
		time->tv_nsec = 0;
		*compressed = false;
	}
	return header_length;
}

static bool prz_ok(struct persistent_ram_zone *prz)
{
	return !!prz && !!(persistent_ram_old_size(prz) +
			   persistent_ram_ecc_string(prz, NULL, 0));
}

static ssize_t ramoops_pstore_read(struct pstore_record *record)
{
	ssize_t size = 0;
	struct ramoops_context *cxt = record->psi->data;
	struct persistent_ram_zone *prz = NULL;
	int header_length = 0;
	bool free_prz = false;

	/*
	 * Ramoops headers provide time stamps for PSTORE_TYPE_DMESG, but
	 * PSTORE_TYPE_CONSOLE and PSTORE_TYPE_FTRACE don't currently have
	 * valid time stamps, so it is initialized to zero.
	 */
	record->time.tv_sec = 0;
	record->time.tv_nsec = 0;
	record->compressed = false;

	/* Find the next valid persistent_ram_zone for DMESG */
	while (cxt->dump_read_cnt < cxt->max_dump_cnt && !prz) {
		prz = ramoops_get_next_prz(cxt->dprzs, cxt->dump_read_cnt++,
					   record);
		if (!prz_ok(prz))
			continue;
		header_length = ramoops_read_kmsg_hdr(persistent_ram_old(prz),
						      &record->time,
						      &record->compressed);
		/* Clear and skip this DMESG record if it has no valid header */
		if (!header_length) {
			persistent_ram_free_old(prz);
			persistent_ram_zap(prz);
			prz = NULL;
		}
	}

	if (!prz_ok(prz) && !cxt->console_read_cnt++)
		prz = ramoops_get_next_prz(&cxt->cprz, 0 /* single */, record);

	if (!prz_ok(prz) && !cxt->pmsg_read_cnt++)
		prz = ramoops_get_next_prz(&cxt->mprz, 0 /* single */, record);

	/* ftrace is last since it may want to dynamically allocate memory. */
	if (!prz_ok(prz)) {
		if (!(cxt->flags & RAMOOPS_FLAG_FTRACE_PER_CPU) &&
		    !cxt->ftrace_read_cnt++) {
			prz = ramoops_get_next_prz(cxt->fprzs, 0 /* single */,
						   record);
		} else {
			/*
			 * Build a new dummy record which combines all the
			 * per-cpu records including metadata and ecc info.
			 */
			struct persistent_ram_zone *tmp_prz, *prz_next;

			tmp_prz = kzalloc(sizeof(struct persistent_ram_zone),
					  GFP_KERNEL);
			if (!tmp_prz)
				return -ENOMEM;
			prz = tmp_prz;
			free_prz = true;

			while (cxt->ftrace_read_cnt < cxt->max_ftrace_cnt) {
				prz_next = ramoops_get_next_prz(cxt->fprzs,
						cxt->ftrace_read_cnt++, record);

				if (!prz_ok(prz_next))
					continue;

				tmp_prz->ecc_info = prz_next->ecc_info;
				tmp_prz->corrected_bytes +=
						prz_next->corrected_bytes;
				tmp_prz->bad_blocks += prz_next->bad_blocks;

				size = pstore_ftrace_combine_log(
						&tmp_prz->old_log,
						&tmp_prz->old_log_size,
						prz_next->old_log,
						prz_next->old_log_size);
				if (size)
					goto out;
			}
			record->id = 0;
		}
	}

	if (!prz_ok(prz)) {
		size = 0;
		goto out;
	}

	size = persistent_ram_old_size(prz) - header_length;

	/* ECC correction notice */
	record->ecc_notice_size = persistent_ram_ecc_string(prz, NULL, 0);

	record->buf = kvzalloc(size + record->ecc_notice_size + 1, GFP_KERNEL);
	if (record->buf == NULL) {
		size = -ENOMEM;
		goto out;
	}

	memcpy(record->buf, (char *)persistent_ram_old(prz) + header_length,
	       size);

	persistent_ram_ecc_string(prz, record->buf + size,
				  record->ecc_notice_size + 1);

out:
	if (free_prz) {
		kvfree(prz->old_log);
		kfree(prz);
	}

	return size;
}

static size_t ramoops_write_kmsg_hdr(struct persistent_ram_zone *prz,
				     struct pstore_record *record)
{
	char hdr[36]; /* "===="(4), %lld(20), "."(1), %06lu(6), "-%c\n"(3) */
	size_t len;

	len = scnprintf(hdr, sizeof(hdr),
		RAMOOPS_KERNMSG_HDR "%lld.%06lu-%c\n",
		(time64_t)record->time.tv_sec,
		record->time.tv_nsec / 1000,
		record->compressed ? 'C' : 'D');
	persistent_ram_write(prz, hdr, len);

	return len;
}

static int notrace ramoops_pstore_write(struct pstore_record *record)
{
	struct ramoops_context *cxt = record->psi->data;
	struct persistent_ram_zone *prz;
	size_t size, hlen;
	unsigned int i, slot;

	if (record->type == PSTORE_TYPE_CONSOLE) {
		if (!cxt->cprz)
			return -ENOMEM;
		persistent_ram_write(cxt->cprz, record->buf, record->size);
		return 0;
	} else if (record->type == PSTORE_TYPE_FTRACE) {
		int zonenum;

		if (!cxt->fprzs)
			return -ENOMEM;
		/*
		 * Choose zone by if we're using per-cpu buffers.
		 */
		if (cxt->flags & RAMOOPS_FLAG_FTRACE_PER_CPU)
			zonenum = smp_processor_id();
		else
			zonenum = 0;

		persistent_ram_write(cxt->fprzs[zonenum], record->buf,
				     record->size);
		return 0;
	} else if (record->type == PSTORE_TYPE_PMSG) {
		pr_warn_ratelimited("PMSG shouldn't call %s\n", __func__);
		return -EINVAL;
	}

	if (record->type != PSTORE_TYPE_DMESG)
		return -EINVAL;

	/*
	 * We could filter on record->reason here if we wanted to (which
	 * would duplicate what happened before the "max_reason" setting
	 * was added), but that would defeat the purpose of a system
	 * changing printk.always_kmsg_dump, so instead log everything that
	 * the kmsg dumper sends us, since it should be doing the filtering
	 * based on the combination of printk.always_kmsg_dump and our
	 * requested "max_reason".
	 */

	/*
	 * Explicitly only take the first part of any new crash.
	 * If our buffer is larger than kmsg_bytes, this can never happen,
	 * and if our buffer is smaller than kmsg_bytes, we don't want the
	 * report split across multiple records.
	 */
	if (record->part != 1)
		return -ENOSPC;

	if (!cxt->dprzs)
		return -ENOSPC;
	if (!cxt->max_dump_cnt)
		return -ENOSPC;
	if (cxt->append_only) {
		for (i = 0; i < cxt->max_dump_cnt; i++) {
			slot = (cxt->dump_write_cnt + i) % cxt->max_dump_cnt;
			prz = cxt->dprzs[slot];
			if (prz && !persistent_ram_used_size(prz))
				break;
		}
		if (i == cxt->max_dump_cnt) {
			pr_err("append-only dmesg slots full; preserving existing records\n");
			return -ENOSPC;
		}
		cxt->dump_write_cnt = (slot + 1) % cxt->max_dump_cnt;
	} else {
		slot = cxt->dump_write_cnt % cxt->max_dump_cnt;
		prz = cxt->dprzs[slot];
	}

	/*
	 * Since this is a new crash dump, we need to reset the buffer in
	 * case it still has an old dump present. Without this, the new dump
	 * will get appended, which would seriously confuse anything trying
	 * to check dump file contents. Specifically, ramoops_read_kmsg_hdr()
	 * expects to find a dump header in the beginning of buffer data, so
	 * we must to reset the buffer values, in order to ensure that the
	 * header will be written to the beginning of the buffer.
	 */
	persistent_ram_zap(prz);

	/* Build header and append record contents. */
	hlen = ramoops_write_kmsg_hdr(prz, record);
	if (!hlen)
		return -ENOMEM;

	size = record->size;
	if (size + hlen > prz->buffer_size)
		size = prz->buffer_size - hlen;
	persistent_ram_write(prz, record->buf, size);

	if (!cxt->append_only)
		cxt->dump_write_cnt = (cxt->dump_write_cnt + 1) %
				      cxt->max_dump_cnt;

	return 0;
}

static int notrace ramoops_pstore_write_user(struct pstore_record *record,
					     const char __user *buf)
{
	if (record->type == PSTORE_TYPE_PMSG) {
		struct ramoops_context *cxt = record->psi->data;

		if (!cxt->mprz)
			return -ENOMEM;
		return persistent_ram_write_user(cxt->mprz, buf, record->size);
	}

	return -EINVAL;
}

static int ramoops_pstore_erase(struct pstore_record *record)
{
	struct ramoops_context *cxt = record->psi->data;
	struct persistent_ram_zone *prz;

	switch (record->type) {
	case PSTORE_TYPE_DMESG:
		if (record->id >= cxt->max_dump_cnt)
			return -EINVAL;
		prz = cxt->dprzs[record->id];
		break;
	case PSTORE_TYPE_CONSOLE:
		prz = cxt->cprz;
		break;
	case PSTORE_TYPE_FTRACE:
		if (record->id >= cxt->max_ftrace_cnt)
			return -EINVAL;
		prz = cxt->fprzs[record->id];
		break;
	case PSTORE_TYPE_PMSG:
		prz = cxt->mprz;
		break;
	default:
		return -EINVAL;
	}

	persistent_ram_free_old(prz);
	persistent_ram_zap(prz);

	return 0;
}

static struct ramoops_context oops_cxt = {
	.pstore = {
		.owner	= THIS_MODULE,
		.name	= "ramoops",
		.open	= ramoops_pstore_open,
		.read	= ramoops_pstore_read,
		.write	= ramoops_pstore_write,
		.write_user	= ramoops_pstore_write_user,
		.erase	= ramoops_pstore_erase,
	},
};

static void ramoops_free_przs(struct ramoops_context *cxt)
{
	int i;

	/* Free pmsg PRZ */
	persistent_ram_free(&cxt->mprz);

	/* Free console PRZ */
	persistent_ram_free(&cxt->cprz);

	/* Free dump PRZs */
	if (cxt->dprzs) {
		for (i = 0; i < cxt->max_dump_cnt; i++)
			persistent_ram_free(&cxt->dprzs[i]);

		kfree(cxt->dprzs);
		cxt->dprzs = NULL;
		cxt->max_dump_cnt = 0;
	}

	/* Free ftrace PRZs */
	if (cxt->fprzs) {
		for (i = 0; i < cxt->max_ftrace_cnt; i++)
			persistent_ram_free(&cxt->fprzs[i]);
		kfree(cxt->fprzs);
		cxt->fprzs = NULL;
		cxt->max_ftrace_cnt = 0;
	}
}

static int ramoops_init_przs(const char *name,
			     struct device *dev, struct ramoops_context *cxt,
			     struct persistent_ram_zone ***przs,
			     phys_addr_t *paddr, size_t mem_sz,
			     ssize_t record_size,
			     unsigned int *cnt, u32 sig, u32 flags)
{
	int err = -ENOMEM;
	int i;
	size_t zone_sz;
	struct persistent_ram_zone **prz_ar;

	/* Allocate nothing for 0 mem_sz or 0 record_size. */
	if (mem_sz == 0 || record_size == 0) {
		*cnt = 0;
		return 0;
	}

	/*
	 * If we have a negative record size, calculate it based on
	 * mem_sz / *cnt. If we have a positive record size, calculate
	 * cnt from mem_sz / record_size.
	 */
	if (record_size < 0) {
		if (*cnt == 0)
			return 0;
		record_size = mem_sz / *cnt;
		if (record_size == 0) {
			dev_err(dev, "%s record size == 0 (%zu / %u)\n",
				name, mem_sz, *cnt);
			goto fail;
		}
	} else {
		*cnt = mem_sz / record_size;
		if (*cnt == 0) {
			dev_err(dev, "%s record count == 0 (%zu / %zu)\n",
				name, mem_sz, record_size);
			goto fail;
		}
	}

	if (*paddr + mem_sz - cxt->phys_addr > cxt->size) {
		dev_err(dev, "no room for %s mem region (0x%zx@0x%llx) in (0x%lx@0x%llx)\n",
			name,
			mem_sz, (unsigned long long)*paddr,
			cxt->size, (unsigned long long)cxt->phys_addr);
		goto fail;
	}

	zone_sz = mem_sz / *cnt;
	zone_sz = ALIGN_DOWN(zone_sz, 2);
	if (!zone_sz) {
		dev_err(dev, "%s zone size == 0\n", name);
		goto fail;
	}

	prz_ar = kcalloc(*cnt, sizeof(**przs), GFP_KERNEL);
	if (!prz_ar)
		goto fail;

	for (i = 0; i < *cnt; i++) {
		char *label;

		if (*cnt == 1)
			label = kasprintf(GFP_KERNEL, "ramoops:%s", name);
		else
			label = kasprintf(GFP_KERNEL, "ramoops:%s(%d/%d)",
					  name, i, *cnt - 1);
		prz_ar[i] = persistent_ram_new(*paddr, zone_sz, sig,
					       &cxt->ecc_info,
					       cxt->memtype, flags, label);
		kfree(label);
		if (IS_ERR(prz_ar[i])) {
			err = PTR_ERR(prz_ar[i]);
			dev_err(dev, "failed to request %s mem region (0x%zx@0x%llx): %d\n",
				name, record_size,
				(unsigned long long)*paddr, err);

			while (i > 0) {
				i--;
				persistent_ram_free(&prz_ar[i]);
			}
			kfree(prz_ar);
			prz_ar = NULL;
			goto fail;
		}
		*paddr += zone_sz;
		prz_ar[i]->type = pstore_name_to_type(name);
	}

	*przs = prz_ar;
	return 0;

fail:
	*cnt = 0;
	return err;
}

static int ramoops_init_prz(const char *name,
			    struct device *dev, struct ramoops_context *cxt,
			    struct persistent_ram_zone **prz,
			    phys_addr_t *paddr, size_t sz, u32 sig)
{
	char *label;

	if (!sz)
		return 0;

	if (*paddr + sz - cxt->phys_addr > cxt->size) {
		dev_err(dev, "no room for %s mem region (0x%zx@0x%llx) in (0x%lx@0x%llx)\n",
			name, sz, (unsigned long long)*paddr,
			cxt->size, (unsigned long long)cxt->phys_addr);
		return -ENOMEM;
	}

	label = kasprintf(GFP_KERNEL, "ramoops:%s", name);
	*prz = persistent_ram_new(*paddr, sz, sig, &cxt->ecc_info,
				  cxt->memtype, PRZ_FLAG_ZAP_OLD, label);
	kfree(label);
	if (IS_ERR(*prz)) {
		int err = PTR_ERR(*prz);

		dev_err(dev, "failed to request %s mem region (0x%zx@0x%llx): %d\n",
			name, sz, (unsigned long long)*paddr, err);
		return err;
	}

	*paddr += sz;
	(*prz)->type = pstore_name_to_type(name);

	return 0;
}

/* Read a u32 from a dt property and make sure it's safe for an int. */
static int ramoops_parse_dt_u32(struct platform_device *pdev,
				const char *propname,
				u32 default_value, u32 *value)
{
	u32 val32 = 0;
	int ret;

	ret = of_property_read_u32(pdev->dev.of_node, propname, &val32);
	if (ret == -EINVAL) {
		/* field is missing, use default value. */
		val32 = default_value;
	} else if (ret < 0) {
		dev_err(&pdev->dev, "failed to parse property %s: %d\n",
			propname, ret);
		return ret;
	}

	/* Sanity check our results. */
	if (val32 > INT_MAX) {
		dev_err(&pdev->dev, "%s %u > INT_MAX\n", propname, val32);
		return -EOVERFLOW;
	}

	*value = val32;
	return 0;
}

static int ramoops_parse_dt(struct platform_device *pdev,
			    struct ramoops_platform_data *pdata)
{
	struct device_node *of_node = pdev->dev.of_node;
	struct device_node *parent_node;
	struct resource *res;
	u32 value;
	int ret;

	dev_dbg(&pdev->dev, "using Device Tree\n");

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(&pdev->dev,
			"failed to locate DT /reserved-memory resource\n");
		return -EINVAL;
	}

	pdata->mem_size = resource_size(res);
	pdata->mem_address = res->start;
	/*
	 * Setting "unbuffered" is deprecated and will be ignored if
	 * "mem_type" is also specified.
	 */
	pdata->mem_type = of_property_read_bool(of_node, "unbuffered");
	/*
	 * Setting "no-dump-oops" is deprecated and will be ignored if
	 * "max_reason" is also specified.
	 */
	if (of_property_read_bool(of_node, "no-dump-oops"))
		pdata->max_reason = KMSG_DUMP_PANIC;
	else
		pdata->max_reason = KMSG_DUMP_OOPS;

#define parse_u32(name, field, default_value) {				\
		ret = ramoops_parse_dt_u32(pdev, name, default_value,	\
					    &value);			\
		if (ret < 0)						\
			return ret;					\
		field = value;						\
	}

	parse_u32("mem-type", pdata->mem_type, pdata->mem_type);
	parse_u32("record-size", pdata->record_size, 0);
	parse_u32("console-size", pdata->console_size, 0);
	parse_u32("ftrace-size", pdata->ftrace_size, 0);
	parse_u32("pmsg-size", pdata->pmsg_size, 0);
	parse_u32("ecc-size", pdata->ecc_info.ecc_size, 0);
	parse_u32("flags", pdata->flags, 0);
	parse_u32("max-reason", pdata->max_reason, pdata->max_reason);

#undef parse_u32

	/*
	 * Some old Chromebooks relied on the kernel setting the
	 * console_size and pmsg_size to the record size since that's
	 * what the downstream kernel did.  These same Chromebooks had
	 * "ramoops" straight under the root node which isn't
	 * according to the current upstream bindings (though it was
	 * arguably acceptable under a prior version of the bindings).
	 * Let's make those old Chromebooks work by detecting that
	 * we're not a child of "reserved-memory" and mimicking the
	 * expected behavior.
	 */
	parent_node = of_get_parent(of_node);
	if (!of_node_name_eq(parent_node, "reserved-memory") &&
	    !pdata->console_size && !pdata->ftrace_size &&
	    !pdata->pmsg_size && !pdata->ecc_info.ecc_size) {
		pdata->console_size = pdata->record_size;
		pdata->pmsg_size = pdata->record_size;
	}
	of_node_put(parent_node);

	return 0;
}

#if IS_ENABLED(CONFIG_TB375FC_KMSG_TAIL)
/*
 * TB375FC: keep a copy of the kernel log tail that the stock kernel can
 * read.
 *
 * The stock 6.1 kernel splits the same persistent RAM into 31 dmesg zones
 * of 4 KiB and rejects larger ones, so none of the 6.18 records is
 * visible after a rollback. Two of those stock slots lie inside the
 * first 6.18 dmesg zone and are rewritten with the stock buffer header
 * format:
 *
 *   slot 30  the newest log text, refreshed every second and at oops/panic
 *   slot 29  the log text just before slot 30, or the first bytes of the
 *            last oops/panic once one has been dumped
 *
 * The slots are written through the existing mapping of dmesg zone 0, so
 * no zones or allocations are added. An oops dump may cover both slots
 * with a large dmesg record; this dumper is registered after pstore's
 * and runs after it, restoring them.
 */
#define TB375FC_KMSG_SLOT_SIZE	0x1000
#define TB375FC_KMSG_TAIL_SLOT	30
#define TB375FC_KMSG_PREV_SLOT	29
/* LK reserves this region for pstore; use it directly if ramoops never probes. */
#define TB375FC_KMSG_DIRECT_BASE	0x48090000ULL
#define TB375FC_KMSG_DIRECT_SIZE	0xe0000
/* Newest log text searched for the start of the oops. */
#define TB375FC_KMSG_SCAN_SIZE	SZ_64K
/* Room for the two header lines at the start of each record. */
#define TB375FC_KMSG_HDR_SIZE	192
#define TB375FC_KMSG_RECORD_SIZE	(TB375FC_KMSG_SLOT_SIZE - \
				 sizeof(struct persistent_ram_buffer))
#define TB375FC_KMSG_TEXT_SIZE	(TB375FC_KMSG_RECORD_SIZE - \
				 TB375FC_KMSG_HDR_SIZE)
#define TB375FC_KMSG_PERIOD	(HZ)
/* Store reason used by the periodic refresh. */
#define TB375FC_KMSG_REFRESH	(-1)
/* A refresh holds the lock for under a millisecond; past this, give up. */
#define TB375FC_KMSG_LOCK_TRIES	200000

struct tb375fc_kmsg_timer {
	struct timer_list timer;
};

static DEFINE_PER_CPU(struct tb375fc_kmsg_timer, tb375fc_kmsg_timers);
static DEFINE_RAW_SPINLOCK(tb375fc_kmsg_lock);
/* Log text is staged here; the crash path searches the whole buffer. */
static char tb375fc_kmsg_text[TB375FC_KMSG_SCAN_SIZE];
static char tb375fc_kmsg_record[2][TB375FC_KMSG_RECORD_SIZE];
static struct persistent_ram_buffer *tb375fc_kmsg_tail;
static struct persistent_ram_buffer *tb375fc_kmsg_prev;
static enum cpuhp_state tb375fc_kmsg_hp_state;
static unsigned long tb375fc_kmsg_last_write;
static unsigned int tb375fc_kmsg_writes;
/* Set once a crash was dumped; the refresh must not replace that head. */
static bool tb375fc_kmsg_crash_dumped;
/* Direct mapping used when the ramoops backend never registered. */
static bool tb375fc_kmsg_direct;
static bool tb375fc_kmsg_dumper_registered;

static void tb375fc_kmsg_commit(struct persistent_ram_buffer *buffer,
				const char *record, size_t len)
{
	/*
	 * The stock reader trusts the header, so the size is published only
	 * after the data: a reset during the copy leaves an empty record
	 * instead of one that claims bytes which were never written.
	 */
	atomic_set(&buffer->size, 0);
	memcpy_toio(buffer->data, record, len);
	WRITE_ONCE(buffer->sig, PERSISTENT_RAM_SIG);
	atomic_set(&buffer->start, 0);
	wmb();
	atomic_set(&buffer->size, len);
}

/* Start of the newest TB375FC_KMSG_TEXT_SIZE bytes of text[0..@end). */
static size_t tb375fc_kmsg_align(const char *text, size_t end)
{
	const char *nl;

	if (end <= TB375FC_KMSG_TEXT_SIZE)
		return 0;

	nl = memchr(text + end - TB375FC_KMSG_TEXT_SIZE, '\n',
		    TB375FC_KMSG_TEXT_SIZE - 1);

	return nl ? nl + 1 - text : end - TB375FC_KMSG_TEXT_SIZE;
}

/* Last occurrence of @needle in text[0..@len), or NULL. */
static const char *tb375fc_kmsg_rfind(const char *text, size_t len,
				      const char *needle)
{
	const char *found = NULL;
	const char *p = text;

	while ((p = strnstr(p, needle, len - (p - text))))
		found = p++;

	return found;
}

/*
 * Offset of the line that starts the last oops or panic in text[0..@len).
 * Returns false when neither is found.
 */
static bool tb375fc_kmsg_crash_start(const char *text, size_t len,
				     size_t *pos)
{
	static const char * const starts[] = {
		"cut here",		/* printed before BUG and WARNING */
		"Internal error",
		"Oops:",
		"Bad mode",
		"kernel BUG at",
		"Unable to handle kernel",
		"CFI failure",
	};
	const char *panic;
	const char *last = NULL;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(starts); i++) {
		const char *found = tb375fc_kmsg_rfind(text, len, starts[i]);

		if (found && (!last || found > last))
			last = found;
	}

	panic = tb375fc_kmsg_rfind(text, len, "Kernel panic - not syncing");

	/*
	 * A completed trace followed by a panic belongs to an earlier,
	 * unrelated warning; the panic is where the crash text starts.
	 */
	if (!last || (panic && panic > last &&
		      tb375fc_kmsg_rfind(last, panic - last, "---[ end trace")))
		last = panic;
	if (!last)
		return false;

	while (last > text && last[-1] != '\n')
		last--;

	*pos = last - text;
	return true;
}

/* One stock-format record: ramoops header line, marker line, log text. */
static size_t tb375fc_kmsg_build(char *record, const char *name, char type,
				 const char *why, u64 first_seq, u64 last_seq,
				 const char *text, size_t text_len)
{
	char header[TB375FC_KMSG_HDR_SIZE];
	struct timespec64 ts = ns_to_timespec64(ktime_get_mono_fast_ns());
	size_t head;

	head = scnprintf(header, sizeof(header),
			 RAMOOPS_KERNMSG_HDR "%lld.%06ld-%c\n"
			 "TB375FC-KMSG-%s %s write=%u reason=%s seq=%llu-%llu\n",
			 (long long)ts.tv_sec, ts.tv_nsec / NSEC_PER_USEC,
			 type, name, init_utsname()->release,
			 tb375fc_kmsg_writes, why,
			 (unsigned long long)first_seq,
			 (unsigned long long)last_seq);
	memcpy(record, header, head);
	memcpy(record + head, text, text_len);

	return head + text_len;
}

/*
 * Take the lock without ever waiting on it: the holder may be a refresh on
 * a CPU that panic() has already stopped. Bounded by tries rather than by
 * time because interrupts are off.
 */
static bool tb375fc_kmsg_lock_irqsave(unsigned long *flags)
{
	unsigned int tries = 0;
	unsigned long f;

	while (!raw_spin_trylock_irqsave(&tb375fc_kmsg_lock, f)) {
		if (++tries >= TB375FC_KMSG_LOCK_TRIES)
			return false;
		cpu_relax();
	}

	*flags = f;
	return true;
}

/*
 * Refresh both slots from the kernel log. Returns false when the lock
 * stayed taken, in which case the slots keep their previous content.
 *
 * @reason: a kmsg_dump_reason, or TB375FC_KMSG_REFRESH for the timer
 */
static bool tb375fc_kmsg_store(int reason)
{
	struct kmsg_dump_iter iter;
	char *text = tb375fc_kmsg_text;
	const char *tail, *prev, *why, *name;
	unsigned long flags;
	char type;
	size_t len, tpos, tlen, ppos, plen, cut;
	u64 first_seq, last_seq;
	bool ret = false;

	if (!tb375fc_kmsg_lock_irqsave(&flags))
		return false;

	/* One refresh per period is enough, whichever CPU fires first. */
	if (!tb375fc_kmsg_tail ||
	    (reason == TB375FC_KMSG_REFRESH &&
	     (READ_ONCE(tb375fc_kmsg_crash_dumped) ||
	      time_before(jiffies, tb375fc_kmsg_last_write +
				       TB375FC_KMSG_PERIOD))))
		goto out;

	kmsg_dump_rewind(&iter);
	/* One past the newest record; kmsg_dump_get_buffer() leaves it. */
	last_seq = iter.next_seq;
	if (!kmsg_dump_get_buffer(&iter, true, text,
				  reason == TB375FC_KMSG_REFRESH ?
					2 * TB375FC_KMSG_TEXT_SIZE :
					sizeof(tb375fc_kmsg_text),
				  &len))
		len = 0;
	tb375fc_kmsg_last_write = jiffies;
	if (!len)
		goto out;

	/* First record staged in @text. */
	first_seq = iter.next_seq;

	/* Slot 30 holds the newest text. */
	tpos = tb375fc_kmsg_align(text, len);
	tail = text + tpos;
	tlen = len - tpos;

	/* Slot 29 holds the start of the crash, or else the text before it. */
	if (reason != TB375FC_KMSG_REFRESH &&
	    tb375fc_kmsg_crash_start(text, len, &ppos)) {
		prev = text + ppos;
		plen = min_t(size_t, TB375FC_KMSG_TEXT_SIZE, len - ppos);
		/* Keep whole lines when the crash text does not fit. */
		for (cut = plen; cut && prev[cut - 1] != '\n'; cut--)
			;
		if (cut)
			plen = cut;
		name = "CRASH";
	} else {
		ppos = tb375fc_kmsg_align(text, tpos);
		prev = text + ppos;
		plen = tpos - ppos;
		name = "PREV";
	}

	if (reason == TB375FC_KMSG_REFRESH) {
		why = "REFRESH";
		type = 'D';
	} else {
		why = kmsg_dump_reason_str(reason);
		type = reason == KMSG_DUMP_PANIC ? 'P' :
		       reason == KMSG_DUMP_OOPS ? 'O' : 'D';
	}

	tb375fc_kmsg_writes++;

	/*
	 * Oldest first: a reset between the two leaves text that overlaps
	 * rather than a gap.
	 */
	plen = tb375fc_kmsg_build(tb375fc_kmsg_record[0], name, type, why,
				  first_seq, last_seq, prev, plen);
	tb375fc_kmsg_commit(tb375fc_kmsg_prev, tb375fc_kmsg_record[0],
			    plen);
	tlen = tb375fc_kmsg_build(tb375fc_kmsg_record[1], "TAIL", type, why,
				  first_seq, last_seq, tail, tlen);
	tb375fc_kmsg_commit(tb375fc_kmsg_tail, tb375fc_kmsg_record[1],
			    tlen);

	if (reason != TB375FC_KMSG_REFRESH)
		WRITE_ONCE(tb375fc_kmsg_crash_dumped, true);
	ret = true;
out:
	raw_spin_unlock_irqrestore(&tb375fc_kmsg_lock, flags);
	return ret;
}

static void tb375fc_kmsg_dump(struct kmsg_dumper *dumper,
			      struct kmsg_dump_detail *detail)
{
	tb375fc_kmsg_store(detail->reason);
}

static struct kmsg_dumper tb375fc_kmsg_dumper = {
	.dump = tb375fc_kmsg_dump,
	.max_reason = KMSG_DUMP_OOPS,
};

static void tb375fc_kmsg_tick(struct timer_list *timer)
{
	struct tb375fc_kmsg_timer *tc = timer_container_of(tc, timer, timer);

	tb375fc_kmsg_store(TB375FC_KMSG_REFRESH);
	/* Pinned timers stay on this CPU when rearmed from their callback. */
	mod_timer(&tc->timer, jiffies + TB375FC_KMSG_PERIOD);
}

static int tb375fc_kmsg_cpu_online(unsigned int cpu)
{
	struct timer_list *timer;

	timer = &per_cpu_ptr(&tb375fc_kmsg_timers, cpu)->timer;

	/* A pinned timer stays in its CPU's base across a hotplug cycle. */
	if (!timer_pending(timer))
		add_timer_on(timer, cpu);

	return 0;
}

static void tb375fc_kmsg_init_zones(struct ramoops_context *cxt)
{
	struct persistent_ram_zone *prz;
	size_t tail_off = TB375FC_KMSG_TAIL_SLOT * TB375FC_KMSG_SLOT_SIZE;
	size_t prev_off = TB375FC_KMSG_PREV_SLOT * TB375FC_KMSG_SLOT_SIZE;

	if (!cxt->dprzs || !cxt->max_dump_cnt)
		return;

	if (cxt->ecc_info.ecc_size) {
		pr_info("TB375FC kmsg tail: disabled, ECC records are not stock-compatible\n");
		return;
	}

	/*
	 * Two layouts reach this point. With the stock 4 KiB record size the
	 * dmesg area is split into per-record zones, so the stock slots are
	 * zones 29 and 30 themselves. With a larger record size slot 0 spans
	 * both, and the offsets have to be added to the first zone. Keep the
	 * per-zone form first: there the slots are managed by ramoops, so a
	 * record write can never cover them.
	 */
	if (cxt->max_dump_cnt > TB375FC_KMSG_TAIL_SLOT &&
	    cxt->record_size == TB375FC_KMSG_SLOT_SIZE) {
		struct persistent_ram_zone *tail = cxt->dprzs[TB375FC_KMSG_TAIL_SLOT];
		struct persistent_ram_zone *prev = cxt->dprzs[TB375FC_KMSG_PREV_SLOT];

		if (!tail || !prev || tail->size < TB375FC_KMSG_SLOT_SIZE ||
		    prev->size < TB375FC_KMSG_SLOT_SIZE) {
			pr_info("TB375FC kmsg tail: disabled, stock slots are too small\n");
			return;
		}

		tb375fc_kmsg_tail = tail->vaddr;
		tb375fc_kmsg_prev = prev->vaddr;

		pr_info("TB375FC kmsg tail: stock slot %d=0x%llx %d=0x%llx, %zu bytes of log text each\n",
			TB375FC_KMSG_TAIL_SLOT, (unsigned long long)tail->paddr,
			TB375FC_KMSG_PREV_SLOT, (unsigned long long)prev->paddr,
			(size_t)TB375FC_KMSG_TEXT_SIZE);
		return;
	}

	prz = cxt->dprzs[0];
	if (!prz || prz->paddr != cxt->phys_addr ||
	    prz->size < tail_off + TB375FC_KMSG_SLOT_SIZE) {
		pr_info("TB375FC kmsg tail: disabled, dmesg zone 0 does not cover stock slots %d and %d\n",
			TB375FC_KMSG_PREV_SLOT, TB375FC_KMSG_TAIL_SLOT);
		return;
	}

	tb375fc_kmsg_tail = prz->vaddr + tail_off;
	tb375fc_kmsg_prev = prz->vaddr + prev_off;

	pr_info("TB375FC kmsg tail: stock slot %d=0x%llx %d=0x%llx, %zu bytes of log text each\n",
		TB375FC_KMSG_TAIL_SLOT,
		(unsigned long long)(cxt->phys_addr + tail_off),
		TB375FC_KMSG_PREV_SLOT,
		(unsigned long long)(cxt->phys_addr + prev_off),
		(size_t)TB375FC_KMSG_TEXT_SIZE);
}

static void tb375fc_kmsg_start(void)
{
	if (!tb375fc_kmsg_tail)
		return;

	/* Registered after pstore's dumper, so this one runs later and wins. */
	if (!tb375fc_kmsg_dumper_registered) {
		kmsg_dump_register(&tb375fc_kmsg_dumper);
		tb375fc_kmsg_dumper_registered = true;
	}

	/* First record right away: it covers hangs before the timers run. */
	tb375fc_kmsg_last_write = jiffies - TB375FC_KMSG_PERIOD;
	tb375fc_kmsg_store(TB375FC_KMSG_REFRESH);
}

/*
 * The early ramoops registration can fail or be skipped before the platform
 * driver probes. Map the bootloader-reserved pstore region directly so the
 * stock-readable slots still receive the first log and every later panic.
 */
static void __init tb375fc_kmsg_direct_start(void)
{
	void __iomem *base;
	size_t tail_off = TB375FC_KMSG_TAIL_SLOT * TB375FC_KMSG_SLOT_SIZE;
	size_t prev_off = TB375FC_KMSG_PREV_SLOT * TB375FC_KMSG_SLOT_SIZE;

	if (tb375fc_kmsg_tail || tb375fc_kmsg_direct)
		return;

	base = ioremap_wc(TB375FC_KMSG_DIRECT_BASE, TB375FC_KMSG_DIRECT_SIZE);
	if (!base) {
		pr_err("TB375FC kmsg tail: cannot map pstore region for direct capture\n");
		return;
	}

	tb375fc_kmsg_tail = (struct persistent_ram_buffer *)(base + tail_off);
	tb375fc_kmsg_prev = (struct persistent_ram_buffer *)(base + prev_off);
	tb375fc_kmsg_direct = true;

	pr_info("TB375FC kmsg tail: direct capture at 0x%llx slots %d/%d\n",
		(unsigned long long)TB375FC_KMSG_DIRECT_BASE,
		TB375FC_KMSG_PREV_SLOT, TB375FC_KMSG_TAIL_SLOT);

	tb375fc_kmsg_start();
}

static bool tb375fc_kmsg_direct_active(void)
{
	return tb375fc_kmsg_direct;
}

static void __init tb375fc_blk_start(void);
static void tb375fc_blk_stop(void);

/*
 * The stock hung task timeout is two minutes, longer than the ~38 s window
 * the watchdog leaves, so a blocked task never gets reported. Shorten it for
 * the diagnostic build; the checker then prints the blocked task's stack
 * before the watchdog resets the board.
 */
#ifdef CONFIG_DETECT_HUNG_TASK
static int __init tb375fc_hung_task_setup(char *str)
{
	unsigned long secs;

	if (!kstrtoul(str, 0, &secs))
		sysctl_hung_task_timeout_secs = secs;
	return 1;
}
__setup("tb375fc.hung_task_timeout=", tb375fc_hung_task_setup);
#endif

static int __init tb375fc_kmsg_late_init(void)
{
	unsigned int cpu;
	int ret;

	/* Independent of the RAM slots: always keep a block-partition copy. */
	tb375fc_blk_start();

	if (!tb375fc_kmsg_tail)
		return 0;

	for_each_possible_cpu(cpu)
		timer_setup(&per_cpu_ptr(&tb375fc_kmsg_timers, cpu)->timer,
			    tb375fc_kmsg_tick, TIMER_IRQSAFE);

	/*
	 * A timer on every CPU: as long as one CPU still takes timer
	 * interrupts, the slots stay fresh.
	 */
	if (IS_ENABLED(CONFIG_HOTPLUG_CPU)) {
		ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN,
					"pstore/ramoops:tb375fc-kmsg",
					tb375fc_kmsg_cpu_online, NULL);
		if (ret >= 0)
			tb375fc_kmsg_hp_state = ret;
		else
			pr_err("TB375FC kmsg tail: hotplug callback registration failed (%d)\n",
			       ret);
	} else {
		ret = -EOPNOTSUPP;
	}

	/* Without hotplug callbacks, CPUs that come later get no timer. */
	if (ret < 0)
		for_each_online_cpu(cpu)
			tb375fc_kmsg_cpu_online(cpu);

	/* The first record predates the initcalls. */
	tb375fc_kmsg_last_write = jiffies - TB375FC_KMSG_PERIOD;
	tb375fc_kmsg_store(TB375FC_KMSG_REFRESH);

	return 0;
}
/*
 * Must run after ramoops (or the direct fallback) has set the slot pointers,
 * and after timers are usable. core_initcall() ran before the postcore
 * ramoops probe, so use late_initcall().
 */
late_initcall(tb375fc_kmsg_late_init);

static void tb375fc_kmsg_stop(void)
{
	unsigned long flags;
	unsigned int cpu;

	tb375fc_blk_stop();

	if (!tb375fc_kmsg_tail)
		return;

	if (tb375fc_kmsg_hp_state >= CPUHP_AP_ONLINE_DYN)
		cpuhp_remove_state(tb375fc_kmsg_hp_state);
	for_each_possible_cpu(cpu)
		timer_shutdown(&per_cpu_ptr(&tb375fc_kmsg_timers, cpu)->timer);
	if (tb375fc_kmsg_dumper_registered) {
		kmsg_dump_unregister(&tb375fc_kmsg_dumper);
		tb375fc_kmsg_dumper_registered = false;
	}

	raw_spin_lock_irqsave(&tb375fc_kmsg_lock, flags);
	tb375fc_kmsg_tail = NULL;
	tb375fc_kmsg_prev = NULL;
	tb375fc_kmsg_direct = false;
	raw_spin_unlock_irqrestore(&tb375fc_kmsg_lock, flags);
}

/*
 * The RAM slots can be wiped by a stock rollback boot before the log is read.
 * Keep an independent copy on the dedicated "pstore" partition (sdc21,
 * 272384 bytes, unused by the stock kernel) so a hang or panic survives any
 * number of reboots.  The writer runs in process context, so normal block
 * I/O is safe; the stock kernel can read the partition with dd and the
 * record format is parsed offline.
 */
#define TB375FC_BLK_PATH	"/dev/block/by-name/pstore"
/* sysfs reports 272384 512-byte sectors for this partition. */
#define TB375FC_BLK_BYTES	(272384ULL * 512)
#define TB375FC_BLK_SLOT_SIZE	0x200000
#define TB375FC_BLK_SLOT_NUM	2
#define TB375FC_BLK_HDR_SIZE	24
#define TB375FC_BLK_MAGIC	"TBFCBLK1"
#define TB375FC_BLK_PERIOD_MS	2000
/*
 * One all-CPU backtrace waits up to 10 s for the targets, so take one only
 * every fifth tick. The log itself is still written on every tick, which keeps
 * fresh text even when a backtrace is slow.
 */
#define TB375FC_BLK_BT_EVERY	5
/*
 * A CPU backtrace only shows tasks that are running. first-stage init blocks
 * in D state, so dump the blocked task stacks too. Use the same slow cadence
 * as the backtrace: every dump costs several KiB of main log ring, and the
 * early history is what we need to keep.
 */
#define TB375FC_BLK_TASK_EVERY	5
#define TB375FC_BLK_TASK_FILTER	TASK_UNINTERRUPTIBLE

static struct delayed_work tb375fc_blk_work;
static struct file *tb375fc_blk_file;
static char *tb375fc_blk_buf;
static unsigned int tb375fc_blk_seq;
static unsigned int tb375fc_blk_ticks;
static bool tb375fc_blk_started;
static bool tb375fc_blk_open_warned;

/*
 * The by-name links are created by first-stage init, which may already be
 * stuck when the log is needed.  Fall back to enumerating block devices and
 * matching the dedicated partition size.
 */
static struct file *tb375fc_blk_open_dev(void)
{
	struct class_dev_iter iter;
	struct device *dev;
	struct file *file = ERR_PTR(-ENODEV);

	class_dev_iter_init(&iter, &block_class, NULL, NULL);
	while ((dev = class_dev_iter_next(&iter))) {
		struct block_device *bdev = dev_to_bdev(dev);

		if (!bdev || bdev_nr_bytes(bdev) != TB375FC_BLK_BYTES)
			continue;
		file = bdev_file_open_by_dev(dev->devt, BLK_OPEN_WRITE, NULL, NULL);
		if (!IS_ERR(file))
			break;
	}
	class_dev_iter_exit(&iter);

	return file;
}

static void tb375fc_blk_dump_once(void)
{
	struct kmsg_dump_iter iter;
	char *text = tb375fc_blk_buf + TB375FC_BLK_HDR_SIZE;
	size_t text_max = TB375FC_BLK_SLOT_SIZE - TB375FC_BLK_HDR_SIZE;
	size_t len = 0;
	loff_t pos;
	u32 crc;
	int slot;
	ssize_t written;

	if (!tb375fc_blk_buf)
		return;

	if (!tb375fc_blk_file) {
		tb375fc_blk_file = filp_open(TB375FC_BLK_PATH,
					     O_WRONLY | O_LARGEFILE, 0);
		if (IS_ERR(tb375fc_blk_file)) {
			tb375fc_blk_file = tb375fc_blk_open_dev();
			if (IS_ERR(tb375fc_blk_file)) {
				tb375fc_blk_file = NULL;
				if (!tb375fc_blk_open_warned) {
					tb375fc_blk_open_warned = true;
					pr_info("TB375FC blk log: pstore partition not found\n");
				}
				return;
			}
		}
		pr_info("TB375FC blk log: opened the pstore partition\n");
	}

	kmsg_dump_rewind(&iter);
	if (!kmsg_dump_get_buffer(&iter, true, text, text_max, &len))
		len = 0;

	memcpy(tb375fc_blk_buf, TB375FC_BLK_MAGIC, 8);
	*(__le32 *)(tb375fc_blk_buf + 8) = cpu_to_le32(++tb375fc_blk_seq);
	*(__le32 *)(tb375fc_blk_buf + 12) = cpu_to_le32((u32)len);
	crc = crc32(0, text, len);
	*(__le32 *)(tb375fc_blk_buf + 16) = cpu_to_le32(crc);
	*(__le32 *)(tb375fc_blk_buf + 20) = cpu_to_le32(0);

	slot = (tb375fc_blk_seq - 1) % TB375FC_BLK_SLOT_NUM;
	pos = (loff_t)slot * TB375FC_BLK_SLOT_SIZE;
	written = kernel_write(tb375fc_blk_file, tb375fc_blk_buf,
			       TB375FC_BLK_HDR_SIZE + len, &pos);
	if (written < 0)
		pr_info("TB375FC blk log: write failed (%zd)\n", written);
	else
		vfs_fsync(tb375fc_blk_file, 0);
}

static void tb375fc_blk_worker(struct work_struct *work)
{
	/* Take the first backtrace on the first tick, so a short boot still records it. */
	if (tb375fc_blk_ticks++ % TB375FC_BLK_BT_EVERY == 0) {
		pr_info("TB375FC blk log: all-CPU backtrace\n");
		trigger_all_cpu_backtrace();
	}
	/* Stagger the task dump against the backtrace so one tick is not huge. */
	if (tb375fc_blk_ticks % TB375FC_BLK_TASK_EVERY == TB375FC_BLK_TASK_EVERY / 2) {
		pr_info("TB375FC blk log: blocked task dump\n");
		show_state_filter(TB375FC_BLK_TASK_FILTER);
	}
	tb375fc_blk_dump_once();
	schedule_delayed_work(&tb375fc_blk_work,
			      msecs_to_jiffies(TB375FC_BLK_PERIOD_MS));
}

/*
 * panic() stops the other CPUs before it calls kmsg_dump(), so a workqueue
 * write is far too late.  Copy the log to the partition here instead, from the
 * only CPU that is still running.  The file is opened at late_initcall and
 * reused; opening it from the panic path would be far less safe.
 */
static int tb375fc_blk_panic(struct notifier_block *nb, unsigned long event,
			     void *data)
{
	if (tb375fc_blk_file)
		tb375fc_blk_dump_once();

	return NOTIFY_DONE;
}

static struct notifier_block tb375fc_blk_panic_nb = {
	.notifier_call = tb375fc_blk_panic,
};

static void __init tb375fc_blk_start(void)
{
	if (tb375fc_blk_started)
		return;

	tb375fc_blk_buf = kvmalloc(TB375FC_BLK_SLOT_SIZE, GFP_KERNEL);
	if (!tb375fc_blk_buf) {
		pr_err("TB375FC blk log: no memory for the record buffer\n");
		return;
	}

	INIT_DELAYED_WORK(&tb375fc_blk_work, tb375fc_blk_worker);
	tb375fc_blk_started = true;

	/*
	 * Write once immediately: a fault during the remaining initcalls would
	 * otherwise leave the partition untouched, because the first timer tick
	 * is a second away and panic() stops the other CPUs first.
	 */
	tb375fc_blk_dump_once();

	atomic_notifier_chain_register(&panic_notifier_list,
				       &tb375fc_blk_panic_nb);
	schedule_delayed_work(&tb375fc_blk_work, msecs_to_jiffies(1000));
}

static void tb375fc_blk_stop(void)
{
	if (!tb375fc_blk_started)
		return;

	atomic_notifier_chain_unregister(&panic_notifier_list,
					 &tb375fc_blk_panic_nb);
	cancel_delayed_work_sync(&tb375fc_blk_work);
	if (!IS_ERR_OR_NULL(tb375fc_blk_file)) {
		filp_close(tb375fc_blk_file, NULL);
		tb375fc_blk_file = NULL;
	}
	kvfree(tb375fc_blk_buf);
	tb375fc_blk_buf = NULL;
	tb375fc_blk_started = false;
}
#endif /* CONFIG_TB375FC_KMSG_TAIL */

static int ramoops_register(struct device *dev,
			    struct ramoops_platform_data *pdata)
{
	struct ramoops_context *cxt = &oops_cxt;
	size_t dump_mem_sz;
	phys_addr_t paddr;
	phys_addr_t end;
	unsigned int i;
	int err = -EINVAL;

	/*
	 * Only a single ramoops area allowed at a time, so fail extra
	 * probes.
	 */
	if (ramoops_registered) {
		pr_err("already initialized\n");
		goto fail_out;
	}

	/* Make sure we didn't get bogus platform data pointer. */
	if (!pdata) {
		pr_err("NULL platform data\n");
		err = -EINVAL;
		goto fail_out;
	}

	if (!pdata->mem_size || (!pdata->record_size && !pdata->console_size &&
			!pdata->ftrace_size && !pdata->pmsg_size)) {
		pr_err("The memory size and the record/console size must be "
			"non-zero\n");
		err = -EINVAL;
		goto fail_out;
	}

	if (pdata->record_size && !is_power_of_2(pdata->record_size))
		pdata->record_size = rounddown_pow_of_two(pdata->record_size);
	if (pdata->console_size && !is_power_of_2(pdata->console_size))
		pdata->console_size = rounddown_pow_of_two(pdata->console_size);
	if (pdata->ftrace_size && !is_power_of_2(pdata->ftrace_size))
		pdata->ftrace_size = rounddown_pow_of_two(pdata->ftrace_size);
	if (pdata->pmsg_size && !is_power_of_2(pdata->pmsg_size))
		pdata->pmsg_size = rounddown_pow_of_two(pdata->pmsg_size);
	if (check_add_overflow(pdata->mem_address,
			       (phys_addr_t)pdata->mem_size, &end)) {
		pr_err("ramoops physical range overflows\n");
		err = -EINVAL;
		goto fail_out;
	}
	pr_debug("ramoops physical range ends at 0x%llx\n",
		 (unsigned long long)end);
	if (pdata->console_size > pdata->mem_size ||
	    pdata->ftrace_size > pdata->mem_size - pdata->console_size ||
	    pdata->pmsg_size > pdata->mem_size - pdata->console_size -
						  pdata->ftrace_size) {
		pr_err("ramoops areas exceed reserved memory size\n");
		err = -EINVAL;
		goto fail_out;
	}

	cxt->size = pdata->mem_size;
	cxt->phys_addr = pdata->mem_address;
	cxt->memtype = pdata->mem_type;
	cxt->record_size = pdata->record_size;
	cxt->console_size = pdata->console_size;
	cxt->ftrace_size = pdata->ftrace_size;
	cxt->pmsg_size = pdata->pmsg_size;
	cxt->flags = pdata->flags;
	cxt->ecc_info = pdata->ecc_info;

	paddr = cxt->phys_addr;

	dump_mem_sz = cxt->size - cxt->console_size - cxt->ftrace_size
			- cxt->pmsg_size;
	err = ramoops_init_przs("dmesg", dev, cxt, &cxt->dprzs, &paddr,
				dump_mem_sz, cxt->record_size,
				&cxt->max_dump_cnt, 0, 0);
	if (err)
		goto fail_init;

#if IS_ENABLED(CONFIG_TB375FC_KMSG_TAIL)
	tb375fc_kmsg_init_zones(cxt);
#endif

	cxt->append_only = IS_ENABLED(CONFIG_TB375FC_PSTORE_APPEND);
	cxt->dump_write_cnt = 0;
	if (cxt->append_only && cxt->max_dump_cnt) {
		for (i = 0; i < cxt->max_dump_cnt; i++) {
			if (cxt->dprzs[i] &&
			    !persistent_ram_used_size(cxt->dprzs[i]))
				break;
		}
		cxt->dump_write_cnt = i;
		if (i == cxt->max_dump_cnt)
			pr_err("all %u append-only dmesg slots are occupied\n",
			       cxt->max_dump_cnt);
	}

	err = ramoops_init_prz("console", dev, cxt, &cxt->cprz, &paddr,
			       cxt->console_size, 0);
	if (err)
		goto fail_init;

	err = ramoops_init_prz("pmsg", dev, cxt, &cxt->mprz, &paddr,
				cxt->pmsg_size, 0);
	if (err)
		goto fail_init;

	cxt->max_ftrace_cnt = (cxt->flags & RAMOOPS_FLAG_FTRACE_PER_CPU)
				? nr_cpu_ids
				: 1;
	err = ramoops_init_przs("ftrace", dev, cxt, &cxt->fprzs, &paddr,
				cxt->ftrace_size, -1,
				&cxt->max_ftrace_cnt, LINUX_VERSION_CODE,
				(cxt->flags & RAMOOPS_FLAG_FTRACE_PER_CPU)
					? PRZ_FLAG_NO_LOCK : 0);
	if (err)
		goto fail_init;

	cxt->pstore.data = cxt;
	/*
	 * Prepare frontend flags based on which areas are initialized.
	 * For ramoops_init_przs() cases, the "max count" variable tells
	 * if there are regions present. For ramoops_init_prz() cases,
	 * the single region size is how to check.
	 */
	cxt->pstore.flags = 0;
	if (cxt->max_dump_cnt) {
		cxt->pstore.flags |= PSTORE_FLAGS_DMESG;
		cxt->pstore.max_reason = pdata->max_reason;
	}
	if (cxt->console_size)
		cxt->pstore.flags |= PSTORE_FLAGS_CONSOLE;
	if (cxt->max_ftrace_cnt)
		cxt->pstore.flags |= PSTORE_FLAGS_FTRACE;
	if (cxt->pmsg_size)
		cxt->pstore.flags |= PSTORE_FLAGS_PMSG;

	/*
	 * Since bufsize is only used for dmesg crash dumps, it
	 * must match the size of the dprz record (after PRZ header
	 * and ECC bytes have been accounted for).
	 */
	if (cxt->pstore.flags & PSTORE_FLAGS_DMESG) {
		cxt->pstore.bufsize = cxt->dprzs[0]->buffer_size;
		cxt->pstore.buf = kvzalloc(cxt->pstore.bufsize, GFP_KERNEL);
		if (!cxt->pstore.buf) {
			pr_err("cannot allocate pstore crash dump buffer\n");
			err = -ENOMEM;
			goto fail_clear;
		}
	}

	err = pstore_register(&cxt->pstore);
	if (err) {
		pr_err("registering with pstore failed\n");
		goto fail_buf;
	}
	ramoops_registered = true;

#if IS_ENABLED(CONFIG_TB375FC_KMSG_TAIL)
	tb375fc_kmsg_start();
#endif

	/*
	 * Update the module parameter variables as well so they are visible
	 * through /sys/module/ramoops/parameters/
	 */
	mem_size = pdata->mem_size;
	mem_address = pdata->mem_address;
	record_size = pdata->record_size;
	ramoops_max_reason = pdata->max_reason;
	ramoops_console_size = pdata->console_size;
	ramoops_pmsg_size = pdata->pmsg_size;
	ramoops_ftrace_size = pdata->ftrace_size;

	if (cxt->append_only) {
		pr_info("TB375FC ramoops: base=0x%llx end=0x%llx size=0x%lx "
			"record=0x%zx "
			"dmesg_slots=%u console=0x%zx ftrace=0x%zx pmsg=0x%zx "
			"ecc=%d next_slot=%u\n",
			(unsigned long long)cxt->phys_addr,
			(unsigned long long)end, cxt->size,
			cxt->record_size, cxt->max_dump_cnt, cxt->console_size,
			cxt->ftrace_size, cxt->pmsg_size,
			cxt->ecc_info.ecc_size, cxt->dump_write_cnt);
		for (i = 0; i < cxt->max_dump_cnt; i++) {
			struct persistent_ram_zone *prz = cxt->dprzs[i];

			pr_info("TB375FC ramoops: dmesg[%u]=0x%llx+0x%zx "
				"used_size=0x%zx\n", i,
				(unsigned long long)prz->paddr, prz->size,
				persistent_ram_used_size(prz));
		}
	} else {
		pr_info("using 0x%lx@0x%llx, ecc: %d\n",
			cxt->size, (unsigned long long)cxt->phys_addr,
			cxt->ecc_info.ecc_size);
	}

	return 0;

fail_buf:
	kvfree(cxt->pstore.buf);
fail_clear:
	cxt->pstore.bufsize = 0;
fail_init:
	ramoops_free_przs(cxt);
fail_out:
	return err;
}

static int ramoops_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ramoops_platform_data *pdata = dev->platform_data;
	struct ramoops_platform_data pdata_local;
	int err;

	if (dev_of_node(dev) && !pdata) {
		pdata = &pdata_local;
		memset(pdata, 0, sizeof(*pdata));

		err = ramoops_parse_dt(pdev, pdata);
		if (err < 0)
			return err;
	}

	return ramoops_register(dev, pdata);
}

static void ramoops_remove(struct platform_device *pdev)
{
	struct ramoops_context *cxt = &oops_cxt;

#if IS_ENABLED(CONFIG_TB375FC_KMSG_TAIL)
	tb375fc_kmsg_stop();
#endif
	pstore_unregister(&cxt->pstore);

	kvfree(cxt->pstore.buf);
	cxt->pstore.bufsize = 0;

	ramoops_free_przs(cxt);
	ramoops_registered = false;
}

static const struct of_device_id dt_match[] = {
	{ .compatible = "ramoops" },
	{}
};
MODULE_DEVICE_TABLE(of, dt_match);

static struct platform_driver ramoops_driver = {
	.probe		= ramoops_probe,
	.remove		= ramoops_remove,
	.driver		= {
		.name		= "ramoops",
		.of_match_table	= dt_match,
	},
};

static inline void ramoops_unregister_dummy(void)
{
	platform_device_unregister(dummy);
	dummy = NULL;
}

static void __init ramoops_fill_pdata(struct ramoops_platform_data *pdata)
{
	memset(pdata, 0, sizeof(*pdata));
	pdata->mem_size = mem_size;
	pdata->mem_address = mem_address;
	pdata->mem_type = mem_type;
	pdata->record_size = record_size;
	pdata->console_size = ramoops_console_size;
	pdata->ftrace_size = ramoops_ftrace_size;
	pdata->pmsg_size = ramoops_pmsg_size;
	/* If "max_reason" is set, its value has priority over "dump_oops". */
	if (ramoops_max_reason >= 0)
		pdata->max_reason = ramoops_max_reason;
	/* Otherwise, if "dump_oops" is set, parse it into "max_reason". */
	else if (ramoops_dump_oops != -1)
		pdata->max_reason = ramoops_dump_oops ? KMSG_DUMP_OOPS
						      : KMSG_DUMP_PANIC;
	/* And if neither are explicitly set, use the default. */
	else
		pdata->max_reason = KMSG_DUMP_OOPS;
	pdata->flags = RAMOOPS_FLAG_FTRACE_PER_CPU;

	/*
	 * For backwards compatibility ramoops.ecc=1 means 16 bytes ECC
	 * (using 1 byte for ECC isn't much of use anyway).
	 */
	pdata->ecc_info.ecc_size = ramoops_ecc == 1 ? 16 : ramoops_ecc;
}

#if IS_ENABLED(CONFIG_TB375FC_PSTORE_APPEND)
#define TB375FC_EVIDENCE_BASE 0x48090000ULL
#define TB375FC_EVIDENCE_SIZE 0xe0000

static bool tb375fc_evidence_only;
static bool tb375fc_evidence_auto;
static void *tb375fc_evidence;

static int __init tb375fc_evidence_setup(char *value)
{
	if (!strcmp(value, "auto")) {
		tb375fc_evidence_auto = true;
		return 1;
	}
	return kstrtobool(value, &tb375fc_evidence_only);
}
early_param("tb375fc.ramoops_evidence_only", tb375fc_evidence_setup);

static bool __init tb375fc_cmdline_has_boot_mode(const char *key,
						 const char *mode)
{
	const char *p = saved_command_line;
	size_t key_len = strlen(key);
	size_t mode_len = strlen(mode);

	if (!p)
		return false;
	while ((p = strstr(p, key))) {
		const char *value = p + key_len;

		if ((p == saved_command_line || isspace(p[-1])) &&
		    !strncmp(value, mode, mode_len) &&
		    (value[mode_len] == '\0' || isspace(value[mode_len])))
			return true;
		p += key_len;
	}
	return false;
}

static bool __init tb375fc_select_evidence_only(void)
{
	if (tb375fc_evidence_only)
		return true;
	if (!tb375fc_evidence_auto)
		return false;

	if (tb375fc_cmdline_has_boot_mode("androidboot.mode=", "fastboot") ||
	    tb375fc_cmdline_has_boot_mode("androidboot.mode=", "fastbootd") ||
	    tb375fc_cmdline_has_boot_mode("androidboot.mode=", "recovery") ||
	    tb375fc_cmdline_has_boot_mode("androidboot.bootmode=", "fastboot") ||
	    tb375fc_cmdline_has_boot_mode("androidboot.bootmode=", "fastbootd") ||
	    tb375fc_cmdline_has_boot_mode("androidboot.bootmode=", "recovery")) {
		tb375fc_evidence_only = true;
		pr_info("TB375FC evidence-only selected by boot mode\n");
		return true;
	}

	pr_info("TB375FC evidence-only auto mode not selected; standard ramoops continues\n");
	tb375fc_evidence_auto = false;
	return false;
}

static bool __init tb375fc_evidence_reserved(void)
{
	struct device_node *root = of_find_node_by_path("/reserved-memory");
	struct device_node *node;
	unsigned int matches = 0;

	if (!root)
		return false;
	for_each_available_child_of_node(root, node) {
		struct reserved_mem *rmem;

		if (!of_device_is_compatible(node, "mediatek,pstore") ||
		    !of_property_read_bool(node, "no-map"))
			continue;
		rmem = of_reserved_mem_lookup(node);
		if (rmem && rmem->base == TB375FC_EVIDENCE_BASE &&
		    rmem->size == TB375FC_EVIDENCE_SIZE)
			matches++;
	}
	of_node_put(root);
	return matches == 1;
}

static void __init tb375fc_capture_evidence(void)
{
	void __iomem *mapping;
	void *snapshot;

	if (mem_address != TB375FC_EVIDENCE_BASE ||
	    mem_size != TB375FC_EVIDENCE_SIZE || !tb375fc_evidence_reserved()) {
		pr_err("TB375FC evidence: no matching reserved pstore region\n");
		return;
	}
	snapshot = kvmalloc(TB375FC_EVIDENCE_SIZE, GFP_KERNEL);
	if (!snapshot)
		return;
	mapping = ioremap_wc(TB375FC_EVIDENCE_BASE, TB375FC_EVIDENCE_SIZE);
	if (!mapping) {
		kvfree(snapshot);
		pr_err("TB375FC evidence: cannot map reserved pstore region\n");
		return;
	}
	memcpy_fromio(snapshot, mapping, TB375FC_EVIDENCE_SIZE);
	iounmap(mapping);
	tb375fc_evidence = snapshot;
}

static ssize_t tb375fc_ramoops_raw_read(struct file *file, struct kobject *kobj,
				      const struct bin_attribute *attr,
				      char *buf, loff_t off, size_t count)
{
	return memory_read_from_buffer(buf, count, &off, tb375fc_evidence,
				       TB375FC_EVIDENCE_SIZE);
}

static const struct bin_attribute tb375fc_ramoops_raw = {
	.attr = { .name = "tb375fc_ramoops_raw", .mode = 0400 },
	.size = TB375FC_EVIDENCE_SIZE,
	.read = tb375fc_ramoops_raw_read,
};

static int __init tb375fc_publish_evidence(void)
{
	int ret;

	if (!tb375fc_evidence)
		return 0;
	ret = sysfs_create_bin_file(kernel_kobj, &tb375fc_ramoops_raw);
	if (ret) {
		kvfree(tb375fc_evidence);
		tb375fc_evidence = NULL;
	}
	return ret;
}
late_initcall(tb375fc_publish_evidence);
#endif

void __init ramoops_early_init(void)
{
	struct ramoops_platform_data pdata;

#if IS_ENABLED(CONFIG_TB375FC_PSTORE_APPEND)
	if (tb375fc_select_evidence_only()) {
		tb375fc_capture_evidence();
		return;
	}
#endif
	/*
	 * Register ramoops right after console_init() so pstore console
	 * receives all buffered early printk output and keeps recording even
	 * if boot hangs before the postcore initcall.
	 */
	if (!ramoops_registered && mem_size) {
		pr_info("registering early persistent store\n");
		ramoops_fill_pdata(&pdata);
		/*
		 * This runs after console_init() but before vfs_caches_init(), so
		 * cdev_map is still NULL.  PSTORE_FLAGS_PMSG would make
		 * pstore_register() call register_chrdev() -> cdev_add() ->
		 * kobj_map(NULL), which faults on domain->lock.  Bootloader bootargs
		 * also override the built-in ramoops.pmsg_size=0, so force the early
		 * instance to dmesg + console only; the late platform driver path
		 * still gets the full geometry.
		 */
		pdata.pmsg_size = 0;
		pdata.ftrace_size = 0;
		if (ramoops_register(NULL, &pdata))
			pr_err("early persistent store registration failed, deferring to platform driver\n");
	}

#if IS_ENABLED(CONFIG_TB375FC_KMSG_TAIL)
	/*
	 * If pstore never came up, the stock-readable slots still have to be
	 * written.  The bootloader-reserved region is fixed, so map it directly
	 * and let the kmsg dumper capture the first panic even when an early
	 * initcall fails before the platform driver probes.
	 */
	if (!ramoops_registered)
		tb375fc_kmsg_direct_start();
#endif
}

static void __init ramoops_register_dummy(void)
{
	struct ramoops_platform_data pdata;

	if (mem_name) {
		phys_addr_t start;
		phys_addr_t size;

		if (reserve_mem_find_by_name(mem_name, &start, &size)) {
			mem_address = start;
			mem_size = size;
		}
	}

	/*
	 * Prepare a dummy platform data structure to carry the module
	 * parameters. If mem_size isn't set, then there are no module
	 * parameters, and we can skip this.
	 */
	if (!mem_size)
		return;

	pr_info("using module parameters\n");
	ramoops_fill_pdata(&pdata);

	dummy = platform_device_register_data(NULL, "ramoops", -1,
			&pdata, sizeof(pdata));
	if (IS_ERR(dummy)) {
		pr_info("could not create platform device: %ld\n",
			PTR_ERR(dummy));
		dummy = NULL;
	}
}

static int __init ramoops_init(void)
{
	int ret;

#if IS_ENABLED(CONFIG_TB375FC_PSTORE_APPEND)
	/* Never normalize or overwrite evidence, even if capture failed. */
	if (tb375fc_evidence_only)
		return 0;
#endif
	if (ramoops_registered)
		return 0;

#if IS_ENABLED(CONFIG_TB375FC_KMSG_TAIL)
	/* The direct capture already owns the fixed region; do not repack it. */
	if (tb375fc_kmsg_direct_active())
		return 0;
#endif

	ramoops_register_dummy();
	ret = platform_driver_register(&ramoops_driver);
	if (ret != 0)
		ramoops_unregister_dummy();

	return ret;
}
postcore_initcall(ramoops_init);

static void __exit ramoops_exit(void)
{
	platform_driver_unregister(&ramoops_driver);
	ramoops_unregister_dummy();
}
module_exit(ramoops_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Marco Stornelli <marco.stornelli@gmail.com>");
MODULE_DESCRIPTION("RAM Oops/Panic logger/driver");
