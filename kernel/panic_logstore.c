// SPDX-License-Identifier: GPL-2.0
/*
 * Panic & optional reboot logstore for Pucci bring-up debugging.
 *
 * - Dumps kmsg tail to Sharp abootlog DRAM region (0xa0080000).
 * - On reboot (when cmdline has pucci_reboot_log=1) or manual trigger,
 *   writes a single 4KB-aligned bounds-checked kmsg tail snapshot to the
 *   'fotadata' partition via block_class lookup (works even inside
 *   first_stage_ramdisk where /dev/block/bootdevice/by-name/fotadata does
 *   not exist).
 * - Never overwrites dtbo_a/dtbo_b/misc, never writes IMEM, and never runs
 *   a background polling thread during normal operation.
 */
#define pr_fmt(fmt) "panic_logstore: " fmt
#include <linux/types.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/genhd.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

/* Sharp abootlog wire format (see drivers/soc/qcom/sharp/shrlog.c) */
#define ABOOTLOG_PHYS		0xa0080000ULL
#define ABOOTLOG_DATA_MAX	4096
struct abootlog_hdr {
	u32 bufsize;
	u32 cur_idx;
	u32 total_size;
	char data[ABOOTLOG_DATA_MAX];
};

#define STORE_MAGIC		"PUCCIPANIC\n"
#define STORE_MAX_BYTES		(128 * 1024)
#define STORE_BLK_SIZE		4096

static bool pucci_reboot_log_enabled;
static struct page *store_io_page;

static int __init pucci_reboot_log_setup(char *str)
{
	pucci_reboot_log_enabled = (!str || !*str || str[0] != '0');
	return 1;
}
__setup("pucci_reboot_log=", pucci_reboot_log_setup);

static void logstore_to_memory(void)
{
	static struct abootlog_hdr hdr;
	struct kmsg_dumper dumper = {0};
	void __iomem *p;
	char line[1024];
	size_t len, off = 0;

	p = memremap(ABOOTLOG_PHYS, sizeof(hdr), MEMREMAP_WB);
	if (!p) {
		pr_err("memremap of abootlog region failed\n");
		return;
	}
	memset(&hdr, 0, sizeof(hdr));
	dumper.active = true;
	while (kmsg_dump_get_line(&dumper, false, line, sizeof(line), &len)) {
		if (off + len <= ABOOTLOG_DATA_MAX) {
			memcpy(hdr.data + off, line, len);
			off += len;
		} else {
			size_t drop = off + len - ABOOTLOG_DATA_MAX;

			memmove(hdr.data, hdr.data + drop,
				ABOOTLOG_DATA_MAX - drop);
			memcpy(hdr.data + ABOOTLOG_DATA_MAX - len, line, len);
			off = ABOOTLOG_DATA_MAX;
		}
	}
	hdr.bufsize = off;
	hdr.cur_idx = 0;
	hdr.total_size = off;
	memcpy_toio(p, &hdr, sizeof(hdr));
	memunmap(p);
	pr_info("wrote %u bytes to abootlog region\n", hdr.bufsize);
}

static int match_part_by_name(struct device *dev, const void *data)
{
	struct hd_struct *part = dev_to_part(dev);

	return part->info && !strcmp(part->info->volname, (const char *)data);
}

static int write_page_to_bdev(struct block_device *bdev, loff_t pos,
			      struct page *page)
{
	struct bio *bio;
	int ret;

	bio = bio_alloc(GFP_NOIO, 1);
	if (!bio)
		return -ENOMEM;
	bio->bi_bdev = bdev;
	bio->bi_iter.bi_sector = pos >> 9;
	bio_add_page(bio, page, STORE_BLK_SIZE, 0);
	bio_set_op_attrs(bio, REQ_OP_WRITE, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

static void logstore_to_fotadata_bdev(const char *tag)
{
	struct device *pdev;
	struct block_device *bdev;
	struct kmsg_dumper dumper = {0};
	dev_t dt;
	loff_t bdev_size, max_bytes, pos;
	char *ring, *page_buf;
	char line[1024];
	size_t len, off = 0, total, written;
	int ret;

	if (!block_class.p || !store_io_page)
		return;

	pdev = class_find_device(&block_class, NULL, "fotadata",
				 match_part_by_name);
	if (!pdev)
		return;
	dt = pdev->devt;
	put_device(pdev);

	bdev = blkdev_get_by_dev(dt, FMODE_WRITE, NULL);
	if (IS_ERR_OR_NULL(bdev))
		return;

	bdev_size = i_size_read(bdev->bd_inode);
	max_bytes = min_t(loff_t, STORE_MAX_BYTES,
			  bdev_size & ~((loff_t)STORE_BLK_SIZE - 1));
	if (max_bytes < STORE_BLK_SIZE * 2) {
		blkdev_put(bdev, FMODE_WRITE);
		return;
	}

	ring = vmalloc(max_bytes);
	if (!ring) {
		blkdev_put(bdev, FMODE_WRITE);
		return;
	}
	memset(ring, 0, max_bytes);

	scnprintf(ring, STORE_BLK_SIZE, "%stag=%s\n",
		  STORE_MAGIC, tag ? tag : "unknown");
	off = STORE_BLK_SIZE;
	dumper.active = true;
	while (kmsg_dump_get_line(&dumper, false, line, sizeof(line), &len)) {
		if (off + len <= (size_t)max_bytes) {
			memcpy(ring + off, line, len);
			off += len;
		} else if (len < (size_t)max_bytes - STORE_BLK_SIZE) {
			size_t body = (size_t)max_bytes - STORE_BLK_SIZE;
			size_t cur = off - STORE_BLK_SIZE;
			size_t drop = cur + len - body;

			if (drop < cur)
				memmove(ring + STORE_BLK_SIZE,
					ring + STORE_BLK_SIZE + drop,
					cur - drop);
			memcpy(ring + max_bytes - len, line, len);
			off = max_bytes;
		}
	}

	total = ALIGN(off, STORE_BLK_SIZE);
	if (total > (size_t)max_bytes)
		total = max_bytes;

	page_buf = page_address(store_io_page);
	written = 0;
	for (pos = 0; pos < (loff_t)total; pos += STORE_BLK_SIZE) {
		memcpy(page_buf, ring + pos, STORE_BLK_SIZE);
		ret = write_page_to_bdev(bdev, pos, store_io_page);
		if (ret) {
			pr_err("fotadata write failed at %lld: %d\n", pos, ret);
			break;
		}
		written += STORE_BLK_SIZE;
	}

	vfree(ring);
	blkdev_put(bdev, FMODE_WRITE);
	pr_info("wrote %zu bytes to fotadata (%u:%u)\n",
		written, MAJOR(dt), MINOR(dt));
}

void do_logstore(void)
{
	pr_info("logstore start\n");
	logstore_to_memory();
	pr_info("logstore done\n");
}

static int logstore_trigger_store(
		const char *buf, const struct kernel_param *kp)
{
	logstore_to_memory();
	logstore_to_fotadata_bdev("trigger");
	return 0;
}
static struct kernel_param_ops logstore_trigger_ops = {
	.set = &logstore_trigger_store,
};
module_param_cb(trigger, &logstore_trigger_ops, NULL, 0644);

static int logstore_restart_notify(struct notifier_block *nb,
				   unsigned long mode, void *cmd)
{
	if (!pucci_reboot_log_enabled)
		return NOTIFY_DONE;

	logstore_to_memory();
	logstore_to_fotadata_bdev(cmd ? (const char *)cmd : "reboot");
	return NOTIFY_DONE;
}

static struct notifier_block logstore_restart_nb = {
	.notifier_call = logstore_restart_notify,
};

static int __init logstore_init(void)
{
	store_io_page = alloc_page(GFP_KERNEL);
	if (!store_io_page)
		pr_err("failed to allocate IO page\n");
	register_reboot_notifier(&logstore_restart_nb);
	return 0;
}
late_initcall(logstore_init);
