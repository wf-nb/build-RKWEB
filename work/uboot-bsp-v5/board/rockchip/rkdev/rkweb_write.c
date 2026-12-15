// SPDX-License-Identifier: GPL-2.0+
/*
 * rkweb - streaming block device writer.
 *
 * The stream is buffered in a RAM window (default 1 MiB) and flushed with
 * blk_dwrite().  Windows that overlap a protected region are handled with a
 * read-modify-write cycle so the running U-Boot and its environment survive.
 */

#include <malloc.h>
#include <part.h>
#include <watchdog.h>
#include <spi.h>
#include <spi_flash.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <time.h>
#include <vsprintf.h>

#include "rkweb.h"

static struct rkweb_job *jb = &g_job;

/* lba0 只读自检结果：-1 未做 / 0 正常 / >0 实际读到的块数 */
static int rkweb_lba0_test = -1;
extern const char *nvme_last_error(void) __attribute__((weak));
extern u32 nvme_alive(void) __attribute__((weak));
extern int nvme_dev_state(char *buf, int len) __attribute__((weak));
extern u32 nvme_ping(void) __attribute__((weak));

static u64 rkweb_align_up(u64 value, u64 align)
{
	return (value + align - 1) / align * align;
}

static int rkweb_job_fail(const char *msg, int err)
{
	const char *extra = (nvme_last_error && nvme_last_error()) ?
			    nvme_last_error() : "";

	if (extra && extra[0])
		snprintf(jb->err, sizeof(jb->err), "%s [%s] [rd0=%d]",
			 msg, extra, rkweb_lba0_test);
	else
		snprintf(jb->err, sizeof(jb->err), "%s [rd0=%d]",
			 msg, rkweb_lba0_test);
	jb->failed = true;
	jb->active = false;
	printf("rkweb: write failed: %s (%d)\n", jb->err, err);
	return err;
}

/*
 * 保留区判定：本次作业带了显式 skip 列表就只认它；否则 preserve 打开时用
 * DT 里的保护区；preserve 关闭时一律不保护（真正的整盘覆盖）。
 */
/* HTTP 层要区分“真断流”和“正卡在写盘里”，所以把作业状态暴露出去 */
bool rkweb_job_active(void)
{
	return jb->active;
}
/*
 * 保护区只为了不把正在跑的这份 U-Boot（还有 env）冲掉。
 * 写的对象不是 self 设备时，那些位置在目标盘上根本不存在
 * 正在运行的引导器，read-modify-write 纯属浪费，而且在 NVMe 上还容易因
 * 读回来失败而整个作业报错。所以非 self 目标直接当作"没有保护区"。
 */
static bool rkweb_job_on_self(void)
{
	struct rkweb *w = &g_rkweb;

	if (w->self < 0 || w->self >= w->ntgt)
		return false;
	return w->tgt[w->self].desc == jb->desc;
}

static bool job_region_hit(u64 off, u64 len)
{
	int i;

	/* 散列模式：哪些不写由调用方给的段表决定 */
	if (jb->nseg)
		return false;
	/* 显式 skip 列表是调用方点名要保护的，跟目标是不是 self 无关 */
	if (jb->nskip) {
		for (i = 0; i < jb->nskip; i++)
			if (off < jb->skip_off[i] + jb->skip_len[i] &&
			    jb->skip_off[i] < off + len)
				return true;
		return false;
	}
	/* 写别的盘：没什么可保护的 */
	if (!rkweb_job_on_self())
		return false;
	if (!jb->preserve)
		return false;
	return rkweb_region_hit(off, len);
}

static bool job_region_next(u64 from, u64 end, u64 *start, u64 *stop)
{
	bool found = false;
	u64 best = 0;
	int i;

	/* 散列模式：段表已经决定写哪里，不再套用 DT 保护区 */
	if (jb->nseg)
		return false;

	if (jb->nskip) {
		for (i = 0; i < jb->nskip; i++) {
			u64 s = max(from, jb->skip_off[i]);
			u64 e = min(end, jb->skip_off[i] + jb->skip_len[i]);

			if (s >= e)
				continue;
			if (!found || s < best) {
				best = s;
				*start = s;
				*stop = e;
				found = true;
			}
		}
		return found;
	}
	if (!rkweb_job_on_self())
		return false;
	if (!jb->preserve)
		return false;
	return rkweb_region_next(from, end, start, stop);
}

/*
 * Copy the part of the window that is not protected and account for it.
 * src is the full window image, dst the device image (same size).
 */
static void rkweb_overlay(u64 base, u32 len, u8 *dst, const u8 *src)
{
	u64 cur = base;
	u64 end = base + len;

	while (cur < end) {
		u64 rs, re;

		if (job_region_next(cur, end, &rs, &re)) {
			if (rs > cur) {
				memcpy(dst + (cur - base), src + (cur - base), rs - cur);
				jb->written += rs - cur;
			}
			jb->skipped += re - rs;
			cur = re;
		} else {
			memcpy(dst + (cur - base), src + (cur - base), end - cur);
			jb->written += end - cur;
			cur = end;
		}
	}
}

/* [base, base+len) 里是否还有不被保护的字节 */
static bool rkweb_any_unprotected(u64 base, u32 len)
{
	u64 cur = base;
	u64 end = base + len;

	while (cur < end) {
		u64 rs, re;

		if (job_region_next(cur, end, &rs, &re)) {
			if (rs > cur)
				return true;
			cur = re;
		} else {
			return true;
		}
	}
	return false;
}

/*
 * 单次 blk_dread/blk_dwrite 的上限。
 * NVMe 驱动里 PRP 池只有 MAX_PRP_POOL(512B)/8 = 64 个条目，
 * 一次最多能跑 65 个 4K 页（约 260 KiB），超了直接失败。
 * rkweb 的窗口默认 4 MiB，所以必须按小块切开读/写。
 * 128 KiB 对 mmc/usb/scsi/nvme 都在安全区。
 */
#define RKWEB_IO_CHUNK		(128 * 1024)	/* NVMe 用：PRP 池 64 条目 */
#define RKWEB_IO_CHUNK_FAST	(1024 * 1024)	/* SATA/MMC/USB 用 */

/* NOR 写窗口上限：见 rkweb_job_begin() 里对 12 秒 stall 判定的说明 */
#define RKWB_NOR_WIN		(64 * 1024)
/* NOR 擦除粒度，日志里 SF 报的就是 4 KiB */
#define RKWB_NOR_ERASE		(4 * 1024)

/* 回读缓冲：只有命中保留区/校验时才需要，按需分配，省一半 malloc */
static u8 *rkweb_job_bak(void)
{
	if (!jb->bak && jb->win_sz)
		jb->bak = malloc(jb->win_sz);
	return jb->bak;
}

/*
 * 单次 blk_dread/blk_dwrite 的块大小，按设备类型选：
 *  - SATA 走 SCSI 层(IF_TYPE_SCSI)，AHCI 的 PRDT 有 AHCI_MAX_SG(56) 项、
 *    每项 4 MiB，SCSI 层 max_bytes_per_req 未设、按 65535 块兜底，
 *    1 MiB 一次完全安全，能把每 MiB 的命令数和 dcache 刷写次数降到 1/8。
 *  - NVMe 仍是 128 KiB（PRP 池限制），扩池后再统一提到 1 MiB。
 */
static u32 rkweb_io_chunk_size(struct blk_desc *desc)
{
	switch (desc->uclass_id) {
	case UCLASS_SCSI:
	case UCLASS_MMC:
	case UCLASS_USB:
	case UCLASS_NVME:
		/*
		 * NVMe 驱动里 lbas = 1 << (max_transfer_shift(20) - lba_shift)
		 * 就是 1MiB，PRP 列表在 nvme_setup_prps() 里按需扩容，
		 * 所以 1MiB 一条命令是驱动本身支持的范围。
		 */
		return RKWEB_IO_CHUNK_FAST;
	default:
		return RKWEB_IO_CHUNK;
	}
}

/*
 * SPI NOR 直写后端。
 *
 * 本构建里 CONFIG_MTD_BLK 没开（.config: "# CONFIG_MTD_BLK is not set"），
 * spi_flash_std_bind() 不会建 mtd_blk 那个块设备，所以 NOR 根本没有
 * blk_desc，blk_dwrite 这条路对它不存在。升级 U-Boot 只能直接调
 * spi_flash_erase_dm()/write_dm()。SFC 驱动走 bounce buffer 做 DMA，
 * cache 一致性由 bounce_buffer_start() 处理，这里不用自己刷 cache。
 */
static struct udevice *rkweb_nor_dev;

static int rkweb_nor_open(void)
{
	int ret;

	if (rkweb_nor_dev)
		return 0;

	ret = spi_flash_probe_bus_cs(CONFIG_SF_DEFAULT_BUS,
				     CONFIG_SF_DEFAULT_CS, &rkweb_nor_dev);
	if (ret || !rkweb_nor_dev) {
		rkweb_nor_dev = NULL;
		printf("rkweb: SPI NOR probe 失败 (%d)\n", ret);
		return ret ? ret : -ENODEV;
	}
	printf("rkweb: SPI NOR 就绪 (bus %d cs %d)\n",
	       CONFIG_SF_DEFAULT_BUS, CONFIG_SF_DEFAULT_CS);

	return 0;
}

/* 按擦除粒度整段擦掉再写；调用方保证区间已按粒度对齐 */
static int rkweb_nor_program(u64 off, u32 len, const u8 *buf)
{
	int ret;

	ret = spi_flash_erase_dm(rkweb_nor_dev, (u32)off, len);
	if (ret)
		return ret;

	return spi_flash_write_dm(rkweb_nor_dev, (u32)off, len, buf);
}

/* 擦除粒度以芯片自报为准，读不到再退回 4 KiB */
static u32 rkweb_nor_erase_size(void)
{
	struct spi_flash *flash = dev_get_uclass_priv(rkweb_nor_dev);

	if (flash && flash->mtd.erasesize)
		return flash->mtd.erasesize;

	return RKWB_NOR_ERASE;
}

static int rkweb_nor_chunk(u64 base, u32 len, u8 *win)
{
	u8 *expect = win;
	int ret;

	if (job_region_hit(base, len)) {
		u8 *bak = rkweb_job_bak();

		if (!bak)
			return rkweb_job_fail("no bak buffer", -ENOMEM);
		ret = spi_flash_read_dm(rkweb_nor_dev, (u32)base, len, bak);
		if (ret) {
			snprintf(jb->err, sizeof(jb->err),
				 "nor read @0x%llx failed (%d)",
				 (unsigned long long)base, ret);
			return rkweb_job_fail(jb->err, ret);
		}
		rkweb_overlay(base, len, bak, win);
		expect = bak;
		ret = rkweb_nor_program(base, len, bak);
	} else {
		jb->written += len;
		ret = rkweb_nor_program(base, len, win);
	}
	if (ret) {
		snprintf(jb->err, sizeof(jb->err),
			 "nor write @0x%llx len 0x%x failed (%d)",
			 (unsigned long long)base, len, ret);
		return rkweb_job_fail(jb->err, ret);
	}

	if (jb->verify) {
		u8 *back = win;

		if (expect == win) {
			back = rkweb_job_bak();
			if (!back)
				return rkweb_job_fail("no bak buffer", -ENOMEM);
		}
		ret = spi_flash_read_dm(rkweb_nor_dev, (u32)base, len, back);
		if (ret)
			return rkweb_job_fail("nor verify read failed", ret);
		if (memcmp(back, expect, len)) {
			snprintf(jb->err, sizeof(jb->err),
				 "nor verify mismatch @0x%llx",
				 (unsigned long long)base);
			return rkweb_job_fail(jb->err, -EIO);
		}
	}

	return 0;
}

static int rkweb_write_chunk(u64 base, u32 len, u8 *win)
{
	struct blk_desc *desc = jb->desc;
	lbaint_t start;
	lbaint_t count;
	u8 *expect = win;
	ulong done;

	if (jb->sf_mode)
		return rkweb_nor_chunk(base, len, win);

	start = base / desc->blksz;
	count = len / desc->blksz;

	if (job_region_hit(base, len)) {
		u8 *bak = rkweb_job_bak();

		if (!bak)
			return rkweb_job_fail("no bak buffer", -ENOMEM);
		done = blk_dread(desc, start, count, bak);
		if (done != count) {
			char msg[96];

			snprintf(msg, sizeof(msg),
				 "read %llu blk @%llu failed (%lu/%llu, blksz %lu)",
				 (unsigned long long)count,
				 (unsigned long long)start, done,
				 (unsigned long long)count, desc->blksz);
			return rkweb_job_fail(msg, -EIO);
		}
		rkweb_overlay(base, len, bak, win);
		expect = bak;
		done = blk_dwrite(desc, start, count, bak);
	} else {
		jb->written += len;
		done = blk_dwrite(desc, start, count, win);
	}
	if (done != count) {
		char msg[96];

		snprintf(msg, sizeof(msg),
			 "write %llu blk @%llu failed (%lu/%llu, blksz %lu)",
			 (unsigned long long)count, (unsigned long long)start, done,
			 (unsigned long long)count, desc->blksz);
		return rkweb_job_fail(msg, -EIO);
	}

	if (jb->verify) {
		u8 *back = win;

		if (expect == win) {
			back = rkweb_job_bak();
			if (!back)
				return rkweb_job_fail("no bak buffer", -ENOMEM);
		}

		done = blk_dread(desc, start, count, back);
		if (done != count)
			return rkweb_job_fail("verify read failed", -EIO);
		if (memcmp(back, expect, len))
			return rkweb_job_fail("verify mismatch", -EIO);
	}

	return 0;
}

static int rkweb_write_window(u64 base, u32 len)
{
	u32 off = 0;

	if (!len)
		return 0;
	if (jb->abort)
		return -ECANCELED;

	/* 整个窗口都落在保护区里：读回来再原样写回没有意义，直接跳过 */
	if (!rkweb_any_unprotected(base, len)) {
		jb->skipped += len;
		return 0;
	}

	/* 按设备类型对应的块大小切，每块走一次 read-modify-write 或直接写 */
	while (off < len) {
		u32 step = jb->sf_mode ? RKWB_NOR_WIN :
			   rkweb_io_chunk_size(jb->desc);
		u32 chunk = min(len - off, step);
		int ret;

		{
			ulong t0 = get_timer(0);

			ret = rkweb_write_chunk(base + off, chunk, jb->win + off);
			jb->io_ms += get_timer(0) - t0;
		}
		if (ret)
			return ret;
		off += chunk;
	}

	return 0;
}

/*
 * 写 uboot 时先把盘头 34 个扇区（保护性 MBR + GPT 主表）读进内存，
 * 作业结束时原样写回。这样即使跳过区间因为目标判定没生效，
 * 分区表也一定还在。
 */
int rkweb_job_keep_gpt(bool on)
{
	u32 blk = jb->desc ? jb->desc->blksz : 512;

	if (!on) {
		jb->keepgpt = false;
		return 0;
	}
	if (!jb->desc)
		return -ENODEV;
	/*
	 * 盘头 34 个扇区已经在 skip 列表里，作业根本写不到它，
	 * 再读一份去回写等于多刷一次 NOR 的 0x0 段（那一段是 RKNS 头 +
	 * DDR + SPL，多刷一次只是徒增风险）。
	 */
	if (job_region_hit(0, (u64)blk * 34)) {
		printf("rkweb: 盘头已在保护区内，不需要 GPT 备份\n");
		return 0;
	}
	if (!jb->gptbak)
		jb->gptbak = malloc(34 * blk);
	if (!jb->gptbak)
		return -ENOMEM;
	if (blk_dread(jb->desc, 0, 34, jb->gptbak) != 34) {
		free(jb->gptbak);
		jb->gptbak = NULL;
		return -EIO;
	}
	jb->keepgpt = true;
	if (memcmp(jb->gptbak + blk, "EFI PART", 8))
		printf("rkweb: gpt header signature invalid, backup is useless\n");
	else
		printf("rkweb: gpt backed up\n");
	return 0;
}

/*
 * 清掉盘尾残留的 GPT 备份表。
 *
 * iStoreOS / ImmortalWrt 的 Rockchip 整盘镜像是纯 MBR（LBA1 全是 0），但它只
 * 覆盖盘头几百 MB。如果这块盘以前用过 GPT，盘尾那 33 个扇区的备份表还在，
 * U-Boot 的 EFI 分区解析就会走 part_efi.c 的 "主表无效 + 备份有效" 分支，
 * 拿备份表把 LBA1..33 重写一遍（日志里的 "Repair the Primary gpt table OK!"），
 * 镜像自带的 MBR 分区表于是被一张旧 GPT 顶掉，分区号全错，boot.scr 再也
 * 找不到。
 *
 * 所以整盘写到 offset 0 且写进去的确实是 MBR 镜像时，把盘尾备份表清零。
 * 镜像本身带 GPT（LBA1 == "EFI PART"）时什么都不做。
 */
static void rkweb_kill_stale_gpt(void)
{
	struct blk_desc *desc = jb->desc;
	u8 *buf, *zbuf;
	ulong n;

	if (!desc || !desc->lba || desc->blksz != 512)
		return;
	/* 只处理整盘写：写到中间某个偏移的作业不该动分区表相关的东西 */
	if (jb->offset)
		return;

	buf = malloc(512);
	if (!buf)
		return;
	if (blk_dread(desc, 0, 1, buf) != 1)
		goto out;
	/* 0x55AA 结尾才是 MBR；不是就说明镜像自带 GPT/裸格式，别碰 */
	if (buf[510] != 0x55 || buf[511] != 0xaa)
		goto out;
	if (blk_dread(desc, 1, 1, buf) == 1 && !memcmp(buf, "EFI PART", 8)) {
		/* 混合表（MBR + GPT），GPT 才是权威，保留 */
		goto out;
	}

	zbuf = calloc(1, 512 * 33);
	if (!zbuf)
		goto out;
	n = blk_dwrite(desc, (lbaint_t)(desc->lba - 33), 33, zbuf);
	printf("rkweb: 盘尾旧 GPT 备份已清零 (%lu/33)\n", n);
	free(zbuf);
out:
	free(buf);
}

/*
 * 解析 "0x8000:0xFF8000,0x1000000:0x40000" 形式的保留区间列表。
 * 逗号分隔，每段是 起始:长度，都按十六进制解释。
 */
int rkweb_job_set_skip(const char *spec)
{
	const char *p = spec;

	jb->nskip = 0;
	if (!spec || !*spec)
		return 0;

	while (*p) {
		u64 off, len;
		const char *sep, *comma;

		sep = strchr(p, ':');
		if (!sep)
			return -EINVAL;
		off = simple_strtoull(p, NULL, 0);
		len = simple_strtoull(sep + 1, NULL, 0);
		if (!len || jb->nskip >= RKWEB_SKIP_MAX)
			return -EINVAL;
		jb->skip_off[jb->nskip] = off;
		jb->skip_len[jb->nskip] = len;
		jb->nskip++;

		comma = strchr(sep, ',');
		if (!comma)
			break;
		p = comma + 1;
	}

	printf("rkweb: skip %d region(s)\n", jb->nskip);
	return 0;
}

/*
 * 解析 "0x800:0x8d000:0x0,0x8e000:0x2b9:0x4000" 形式的段表，
 * 每段是 文件偏移:长度:设备偏移，全部按十六进制解释。
 */
int rkweb_job_set_segments(const char *spec)
{
	const char *p = spec;

	jb->nseg = 0;
	jb->cur_seg = 0;
	jb->win_dev = 0;
	if (!spec || !*spec)
		return 0;

	while (*p) {
		u64 foff, size, doff;
		const char *c1, *c2, *comma;

		c1 = strchr(p, ':');
		if (!c1)
			return -EINVAL;
		c2 = strchr(c1 + 1, ':');
		if (!c2)
			return -EINVAL;

		foff = simple_strtoull(p, NULL, 0);
		size = simple_strtoull(c1 + 1, NULL, 0);
		doff = simple_strtoull(c2 + 1, NULL, 0);

		if (!size || jb->nseg >= RKWEB_SEG_MAX)
			return -EINVAL;
		if (doff + size > (u64)jb->desc->lba * jb->desc->blksz) {
			printf("rkweb: segment 0x%llx+0x%llx past end of device\n",
			       doff, size);
			return -ERANGE;
		}
		jb->seg[jb->nseg].file_off = foff;
		jb->seg[jb->nseg].size = size;
		jb->seg[jb->nseg].dev_off = doff;
		jb->nseg++;

		comma = strchr(c2 + 1, ',');
		if (!comma)
			break;
		p = comma + 1;
	}

	printf("rkweb: scatter over %d segment(s)\n", jb->nseg);
	return 0;
}

/*
 * NVMe 单步自测：先读 1 块确认设备活着，再写 1 块；
 * 失败时把「磁盘 BAR/配置空间/PCIe 链路」的前后快照打进网页报错栏。
 */
static int rkweb_nvme_selftest(struct blk_desc *desc, int tgt)
{
	char pre[180] = "", post[180] = "";
	u64 lba;
	ulong rd, wr;
	u32 ping = 0;

	if (strncmp(g_rkweb.tgt[tgt].id, "nvme", 4))
		return 0;

	lba = desc->lba - (32u << 20) / desc->blksz;
	memset(jb->win, 0xa5, 128 * 1024);

	if (nvme_ping)
		ping = nvme_ping();
	if (nvme_dev_state)
		nvme_dev_state(pre, sizeof(pre));
	printf("rkweb: selftest admin ping %u | %s\n", ping, pre);

	rd = blk_dread(desc, lba, 1, jb->bak);
	if (nvme_dev_state)
		nvme_dev_state(pre, sizeof(pre));
	printf("rkweb: selftest pre rd %lu/1 | %s\n", rd, pre);

	wr = blk_dwrite(desc, lba, 1, jb->win);
	if (nvme_dev_state)
		nvme_dev_state(post, sizeof(post));
	printf("rkweb: selftest w 1 blk -> %lu | %s\n", wr, post);

	snprintf(jb->err, sizeof(jb->err),
		 "selftest @%llu | ping %u | rd %lu/1 pre[%s] wr %lu/1 post[%s]",
		 (unsigned long long)lba, ping, rd, pre, wr, post);

	if (rd != 1 || wr != 1) {
		jb->failed = true;
		jb->active = false;
		return -EIO;
	}

	return 0;
}

int rkweb_job_begin(int tgt, u64 offset, u64 size, bool preserve,
		    const u8 *sha, bool verify)
{
	struct rkweb *w = &g_rkweb;
	struct blk_desc *desc;
	u32 win;

	rkweb_job_drop();

	if (tgt < 0 || tgt >= w->ntgt)
		return -ENODEV;
	desc = w->tgt[tgt].desc;
	if (!desc)
		return -ENODEV;
	if (!size)
		return -EINVAL;
	if (offset % desc->blksz)
		return -EINVAL;
	if (offset + size > w->tgt[tgt].bytes)
		return -ERANGE;
	if (!preserve && !w->allow_full)
		return -EPERM;

	win = w->win_sz / desc->blksz * desc->blksz;
	if (win < desc->blksz * 8)
		win = desc->blksz * 8;

	/*
	 * SPI NOR 只有 4 KiB 擦除粒度：擦 4 MiB 要 1024 次，几十秒。
	 * rkweb 是单线程，这段全在 HTTP 收包回调里同步跑完，期间 lwIP
	 * 一个包都不处理；上层 12 秒收不到数据就判 upload stalled 并
	 * RST 连接，网页那边显示“连接中断：板卡可能仍在写入”。
	 * 升级 uboot 正好是 4 MiB，一下就把整个窗口写满了，必踩。
	 * 把 NOR 的窗口压到 256 KiB，每片几秒就回一次轮询。
	 */
	if (desc->uclass_id == UCLASS_MTD && win > RKWB_NOR_WIN)
		win = RKWB_NOR_WIN;

	/* 大窗口能把 eMMC 的多块写拉长，malloc 不到就逐步退让 */
	for (;;) {
		jb->win = malloc(win);
		if (jb->win)
			break;
		if (win <= desc->blksz * 8)
			return -ENOMEM;
		printf("rkweb: malloc %u KiB failed, retry %u KiB\n",
		       win >> 10, (win / 2) >> 10);
		win /= 2;
	}
	/* bak 按需分配（保留区回读 / verify），默认不占内存 */
	jb->bak = NULL;
	printf("rkweb: window %u KiB, chunk %u KiB\n", win >> 10,
	       rkweb_io_chunk_size(desc) >> 10);

	jb->active = true;
	jb->preserve = preserve;
	jb->verify = verify;
	jb->tgt = tgt;
	jb->desc = desc;
	jb->sf_mode = false;
	jb->blksz = desc->blksz;
	jb->offset = offset;
	jb->size = size;
	jb->win_sz = win;

	/*
	 * 上板排查用：开工前先读一块（不写任何数据），
	 * 只读读的通不通就能分清是 IO 队列坏了还是写数据路径坏了。
	 */
	/*
	 * NVMe 自检会读一块再写一块（会动盘上那一块的数据），
	 * 只在排查链路问题时用：setenv rkweb_selftest 1 才跑，
	 * 默认关闭，刷机时不再往页面刷 selftest 日志。
	 */
	if (jb->win && desc->uclass_id == UCLASS_NVME &&
	    env_get_ulong("rkweb_selftest", 10, 0) && rkweb_job_bak()) {
		int st = rkweb_nvme_selftest(desc, tgt);

		if (st)
			return st;
	}
	jb->start_ms = get_timer(0);
	/* 每次作业都从干净状态开始：上一次的段表/保留区不能漏到这一次 */
	jb->keepgpt = false;
	jb->gptbak = NULL;
	jb->nseg = 0;
	jb->cur_seg = 0;
	jb->win_dev = 0;
	jb->nskip = 0;
	if (sha) {
		memcpy(jb->want, sha, SHA256_SUM_LEN);
		jb->has_sha = true;
	}
	/* 浏览器不给 sha 时不白算一遍：软件 sha256 是每字节一次开销 */
	jb->do_sha = sha || env_get_ulong("rkweb_sum", 10, 0);
	if (jb->do_sha)
		sha256_starts(&jb->sha);

	printf("rkweb: flash %s off 0x%llx size 0x%llx preserve %d verify %d\n",
	       w->tgt[tgt].id, offset, size, preserve, verify);

	return 0;
}

/*
 * 没有块设备的设备也能刷：SPI NOR 直写。
 *
 * 这条路径只服务「网页升级 U-Boot」：偏移是板级 FIT_OFF(0x800000)，
 * 大小是 4 MiB，写之前把 NOR 上的保护区（IDB/SPL/env）列进 skip 表，
 * 由调用方用 rkweb_job_skip() 逐段传进来，这里不再猜。
 */
int rkweb_job_begin_sf(u64 offset, u64 size, bool preserve, bool verify)
{
	u32 erase, win = RKWB_NOR_WIN;
	int ret;

	rkweb_job_drop();

	ret = rkweb_nor_open();
	if (ret)
		return ret;
	if (!size)
		return -EINVAL;

	erase = rkweb_nor_erase_size();
	/* 擦除只能按粒度来，偏移和长度都得对齐 */
	if ((offset | size) & (erase - 1))
		return -EINVAL;

	win = win / erase * erase;
	if (win < erase)
		win = erase;

	for (;;) {
		jb->win = malloc(win);
		if (jb->win)
			break;
		if (win <= erase)
			return -ENOMEM;
		printf("rkweb: malloc %u KiB failed, retry %u KiB\n",
		       win >> 10, (win / 2) >> 10);
		win = win / 2 / erase * erase;
		if (win < erase)
			win = erase;
	}

	jb->bak = NULL;
	jb->active = true;
	jb->preserve = preserve;
	jb->verify = verify;
	jb->tgt = -1;
	jb->desc = NULL;
	jb->sf_mode = true;
	jb->blksz = erase;
	jb->offset = offset;
	jb->size = size;
	jb->win_sz = win;
	jb->win_len = 0;
	jb->got = 0;
	jb->written = 0;
	jb->skipped = 0;
	jb->feeds = 0;
	jb->io_ms = 0;
	jb->failed = false;
	jb->abort = false;
	jb->has_sha = false;
	jb->do_sha = false;
	jb->keepgpt = false;
	jb->gptbak = NULL;
	jb->nseg = 0;
	jb->cur_seg = 0;
	jb->win_dev = 0;
	jb->nskip = 0;
	jb->err[0] = '\0';
	jb->start_ms = get_timer(0);

	printf("rkweb: nor 直写 off 0x%llx size 0x%llx window %u KiB erase %u KiB\n",
	       offset, size, win >> 10, erase >> 10);

	return 0;
}

/*
 * update.img 的散列写入。
 *
 * 浏览器把 RKFW/RKAF 解析成 "文件偏移:长度:设备偏移" 三元组列表传进来，
 * 这里只负责按文件顺序把每一段落到设备上。段与段之间的空隙（RKAF 头、
 * package-file 清单、被跳过的 bootloader/uboot/trust）直接丢弃。
 */
static int scatter_flush(void)
{
	u32 blksz, pad;
	int ret;

	if (!jb->win_len)
		return 0;

	blksz = jb->desc->blksz;
	pad = rkweb_align_up(jb->win_len, blksz) - jb->win_len;
	if (pad) {
		memset(jb->win + jb->win_len, 0xff, pad);
		jb->win_len += pad;
	}

	ret = rkweb_write_window(jb->win_dev, jb->win_len);
	jb->win_len = 0;
	return ret;
}

static int scatter_push(const u8 *buf, u32 len)
{
	while (len) {
		struct rkweb_seg *s;
		u64 seg_end;
		u32 n;

		while (jb->cur_seg < jb->nseg &&
		       jb->got >= jb->seg[jb->cur_seg].file_off + jb->seg[jb->cur_seg].size)
			jb->cur_seg++;

		if (jb->cur_seg >= jb->nseg) {
			/* 最后一个分区之后的填充，丢掉即可 */
			jb->skipped += len;
			jb->got += len;
			return 0;
		}

		s = &jb->seg[jb->cur_seg];
		seg_end = s->file_off + s->size;

		if (jb->got < s->file_off) {
			n = min((u64)len, s->file_off - jb->got);
			jb->skipped += n;
			jb->got += n;
			buf += n;
			len -= n;
			continue;
		}

		n = min((u64)len, seg_end - jb->got);

		while (n) {
			u64 dev = s->dev_off + (jb->got - s->file_off);
			u32 room = jb->win_sz - jb->win_len;
			u32 c = min((u64)room, (u64)n);
			int ret;

			if (!jb->win_len) {
				jb->win_dev = dev;
			} else if (jb->win_dev + jb->win_len != dev) {
				ret = scatter_flush();
				if (ret)
					return ret;
				jb->win_dev = dev;
			}

			memcpy(jb->win + jb->win_len, buf, c);
			jb->win_len += c;
			jb->got += c;
			buf += c;
			len -= c;
			n -= c;

			if (jb->win_len == jb->win_sz) {
				ret = scatter_flush();
				if (ret)
					return ret;
			}
		}
	}

	return 0;
}

/* 普通整段写入：文件偏移就是设备偏移 */
static int linear_push(const u8 *buf, u32 len)
{
	while (len) {
		u32 room = jb->win_sz - jb->win_len;
		u32 n = min(room, len);
		int ret;

		memcpy(jb->win + jb->win_len, buf, n);
		jb->win_len += n;
		jb->got += n;
		buf += n;
		len -= n;

		if (jb->win_len == jb->win_sz) {
			ret = rkweb_write_window(jb->offset + jb->got - jb->win_len,
						 jb->win_len);
			if (ret)
				return ret;
			jb->win_len = 0;
		}
	}

	return 0;
}

int rkweb_job_push(const u8 *buf, u32 len)
{
	/*
	 * 进度按 1 MiB 打，16 MiB 以上的整包再退到 16 MiB 一打；
	 * 以前固定 16 MiB，升级 4 MiB 的 uboot 时整段没有任何日志，
	 * 断连了也看不出写到哪。
	 */
	u32 shift = (jb->size && jb->size <= (16 * 1024 * 1024)) ? 20 : 24;
	u32 last_tick = jb->got >> shift;
	int ret;
	if (!jb->active)
		return -EINVAL;
	if (jb->abort)
		return -ECANCELED;
	if (jb->got + len > jb->size)
		return -EINVAL;

	/* 整个上传流都要参与 sha256，包括被跳过的段 */
	if (jb->do_sha)
		sha256_update(&jb->sha, buf, len);

	jb->feeds++;

	if (jb->nseg)
		ret = scatter_push(buf, len);
	else
		ret = linear_push(buf, len);
	if (ret)
		return ret;

	if ((jb->got >> shift) != last_tick) {
		ulong ms = get_timer(jb->start_ms);

		last_tick = jb->got >> shift;
		printf("rkweb: %llu / %llu MiB, %llu KiB/s, io %lu ms / %lu ms, %llu seg\n",
		       jb->got >> 20, jb->size >> 20,
		       ms ? (u64)jb->written * 1000 / ms : 0,
		       jb->io_ms, ms, jb->feeds);
	}

	return 0;
}

int rkweb_job_end(void)
{
	int ret = 0;

	if (!jb->active)
		return -EINVAL;

	if (jb->nseg) {
		ret = scatter_flush();
		if (ret)
			return ret;
	} else if (jb->win_len) {
		u32 len = jb->win_len;
		u32 padded = rkweb_align_up(len, jb->blksz);
		u32 pad = padded - len;

		/* the padding beyond the image must not clobber its neighbour */
		if (pad) {
			memset(jb->win + len, 0xff, pad);
			jb->win_len = padded;
			jb->got += pad;
		}
		ret = rkweb_write_window(jb->offset + jb->got - jb->win_len, padded);
		jb->got -= pad;
		jb->win_len = 0;
		if (ret)
			return ret;
	}

	/*
	 * 整盘写 MBR 镜像后，清掉盘尾那张会让 U-Boot 复活旧分区表的 GPT 备份。
	 * 只有整盘写（偏移 0）才会换掉分区表；升级 uboot 是往 8 MiB 写一片
	 * FIT，不该去动分区类型缓存，更不该在 NOR 上多做一轮探测。
	 */
	if (!ret && !jb->sf_mode && jb->offset == 0) {
		rkweb_kill_stale_gpt();
		/* 分区表变了，让后面的 part 查询按新表重新探测 */
		jb->desc->part_type = PART_TYPE_UNKNOWN;
		part_init(jb->desc);
	}

	if (!jb->sf_mode && jb->keepgpt && jb->gptbak) {
		ulong g = blk_dwrite(jb->desc, 0, 34, jb->gptbak);

		if (g != 34) {
			printf("rkweb: gpt restore failed (%lu/34)\n", g);
			ret = ret ? ret : -EIO;
		} else {
			printf("rkweb: gpt restored\n");
		}
	}

	if (jb->do_sha)
		sha256_finish(&jb->sha, jb->digest);
	jb->active = false;

	if (jb->has_sha && memcmp(jb->digest, jb->want, SHA256_SUM_LEN)) {
		snprintf(jb->err, sizeof(jb->err), "sha256 mismatch");
		jb->failed = true;
		printf("rkweb: sha256 mismatch, data written anyway\n");
	}

	printf("rkweb: done %llu written, %llu skipped, %lu ms\n",
	       jb->written, jb->skipped, get_timer(jb->start_ms));

	return ret;
}

void rkweb_job_drop(void)
{
	if (jb->active)
		printf("rkweb: dropping active job\n");
	/*
	 * 上传中途断开、被中止或者出错时走的是这条路径，不是 rkweb_job_end()。
	 * 已经写出去的窗口可能把盘头覆盖了，这里必须把备份的分区表写回去，
	 * 否则一次断连就能把 GPT 弄没。
	 */
	if (jb->active && jb->desc && jb->keepgpt && jb->gptbak && jb->written) {
		ulong g = blk_dwrite(jb->desc, 0, 34, jb->gptbak);

		printf("rkweb: gpt restored after drop (%lu/34)\n", g);
	}
	free(jb->win);
	free(jb->bak);
	free(jb->gptbak);
	memset(jb, 0, sizeof(*jb));
}

int rkweb_job_json(char *buf, int len)
{
	struct rkweb *w = &g_rkweb;
	u64 percent = 0;
	ulong elapsed = jb->start_ms ? get_timer(jb->start_ms) : 0;
	u64 kbps = 0;

	if (jb->size)
		percent = jb->got * 100 / jb->size;
	if (elapsed)
		kbps = jb->written / elapsed;	/* KiB per second */

	return snprintf(buf, len,
			"{\"active\":%d,\"failed\":%d,\"abort\":%d,"
			"\"target\":\"%s\",\"offset\":%llu,\"size\":%llu,"
			"\"got\":%llu,\"written\":%llu,\"skipped\":%llu,"
			"\"percent\":%llu,\"kibps\":%llu,\"ms\":%lu,"
			"\"sha\":%d,\"sha_ok\":%d,\"verify\":%d,\"preserve\":%d,"
			"\"err\":\"%s\"}",
			jb->active, jb->failed, jb->abort,
			(jb->tgt >= 0 && jb->tgt < w->ntgt) ? w->tgt[jb->tgt].id : "",
			jb->offset, jb->size, jb->got, jb->written, jb->skipped,
			percent, kbps, elapsed,
			jb->has_sha,
			jb->has_sha ? !memcmp(jb->digest, jb->want, SHA256_SUM_LEN) : 0,
			jb->verify, jb->preserve, jb->err);
}
