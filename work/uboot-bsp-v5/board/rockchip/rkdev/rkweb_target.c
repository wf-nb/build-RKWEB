// SPDX-License-Identifier: GPL-2.0+
/*
 * rkweb - block device discovery and write protection regions.
 */

#include <dm.h>
#include <dm/device.h>
#include <dm/device-internal.h>
#include <dm/lists.h>
#include <dm/uclass.h>
#include <dm/ofnode.h>
#include <env.h>
#include <bidram.h>
#include <version.h>
#include <init.h>
#include <asm/io.h>
#include <asm/arch-rockchip/sdram.h>
#include <asm/global_data.h>
#include <malloc.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <vsprintf.h>
#if CONFIG_IS_ENABLED(PCI)
#include <pci.h>
#endif

#include "rkweb.h"
#include "rkweb_layout.h"

DECLARE_GLOBAL_DATA_PTR;

struct rkweb_iface {
	enum uclass_id cls;
	const char *name;
	const char *probe;
};

static const struct rkweb_iface ifaces[] = {
	{ UCLASS_MMC,	"mmc",	"mmc rescan" },
	{ UCLASS_NVME,	"nvme",	"nvme scan" },
	{ UCLASS_SCSI,	"scsi",	"scsi scan" },
	/*
	 * 必须是 "usb reset" 而不是 "usb start"：do_usb() 里 start 分支
	 * 一旦 usb_started 就直接 return 0，后插的 U 盘永远不会被枚举。
	 * reset 会走 usb_stop()（unbind 所有 rh 子设备）+ 重新 scan，
	 * 网页上点"重新扫描设备"才能真正刷出当前插着的 USB 盘。
	 */
	{ UCLASS_USB,	"usb",	"usb reset" },
	{ UCLASS_AHCI,	"sata",	"scsi scan" },
	{ UCLASS_VIRTIO, "virtio", NULL },
};

static const char *rkweb_iface_name(enum uclass_id cls)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ifaces); i++)
		if (ifaces[i].cls == cls)
			return ifaces[i].name;
	return NULL;
}

static bool rkweb_type_enabled(const char *name)
{
	struct rkweb *w = &g_rkweb;
	int i;

	for (i = 0; i < w->ntype; i++)
		if (!strcmp(w->type[i], name))
			return true;
	return false;
}

/*
 * UFS 在 U-Boot 里是挂在 SCSI 框架下的一块逻辑盘：
 *   blk 设备（UCLASS_BLK）-> 父 ufs_scsi（UCLASS_SCSI）-> 父 UFS 控制器（UCLASS_UFS）
 * blk_desc->uclass_id 还是 UCLASS_SCSI，光看 desc 分不出 SATA 与 UFS，
 * 所以往上翻两级父设备。rkweb 里把它单独叫 ufsN。
 */
static bool rkweb_blk_is_ufs(struct udevice *blk)
{
	struct udevice *scsi = dev_get_parent(blk);
	struct udevice *ufs;

	if (!scsi)
		return false;
	ufs = dev_get_parent(scsi);
	return ufs && device_get_uclass_id(ufs) == UCLASS_UFS;
}

/*
 * env rkweb_scan：逗号分隔允许枚举的接口类（mmc,usb,nvme,scsi,sata），
 * 网页上勾选用。未设置时回退 DT targets 解析出的 w->type[]。
 * 返回 true 表示该类本次允许枚举。
 */
static bool rkweb_scan_enabled(const char *name)
{
	const char *env = env_get("rkweb_scan");
	char buf[48];
	char *tok;

	/* env 未定义：回退 DT targets 解析出的 w->type[] */
	if (!env)
		return rkweb_type_enabled(name);

	strlcpy(buf, env, sizeof(buf));
	tok = strtok(buf, ",");
	while (tok) {
		while (*tok == ' ')
			tok++;
		if (!strcmp(tok, name))
			return true;
		tok = strtok(NULL, ",");
	}
	/* env 已定义但为空（全不勾选）：所有接口都跳过 */
	return false;
}

/*
 * only 非空时只枚举这一种接口（进页面只扫 eMMC/TF 用），
 * 否则按 DT 的 targets 列表 / env rkweb_scan 过滤。
 * UFS 挂在 scsi 口上：老配置里只写了 scsi 的，也把 UFS 一并亮出来。
 */
static bool rkweb_scan_want(const char *name, const char *only)
{
	if (only)
		return !strcmp(name, only);
	if (rkweb_scan_enabled(name))
		return true;
	return name && !strcmp(name, "ufs") && rkweb_scan_enabled("scsi");
}

static void rkweb_target_add(struct rkweb_target *t, struct blk_desc *desc,
			     const char *name, const char *pname, int idnum)
{
	memset(t, 0, sizeof(*t));
	t->type = name;
	t->cls = desc->uclass_id;
	t->devnum = desc->devnum;
	t->desc = desc;
	t->bytes = (u64)desc->lba * desc->blksz;
	t->ro = false;
	snprintf(t->id, sizeof(t->id), "%s%d", name, idnum);
	snprintf(t->label, sizeof(t->label), "%s%d %llu MiB", name, idnum,
		 t->bytes >> 20);
	if (pname)
		snprintf(t->pname, sizeof(t->pname), "%s", pname);
}


#if CONFIG_IS_ENABLED(PCI)
/* 大类名，够看清是什么设备就行 */
static const char *rkweb_pci_class_name(u32 cls)
{
	switch (cls) {
	case 0x01: return "storage";
	case 0x02: return "network";
	case 0x03: return "display";
	case 0x04: return "multimedia";
	case 0x06: return "bridge";
	case 0x08: return "system";
	case 0x0c: return "serial";
	default:   return "device";
	}
}

/*
 * 把枚举到的 PCIe 设备打出来：只报非桥设备，一行一个 vid:did + 类别。
 * 桥上不去的东西（比如 NVMe 盘、网卡芯片）就是用户想看的"设备名字"。
 */
static void rkweb_pci_report(void)
{
	struct udevice *dev;
	u16 vid, did;
	u32 cls_rev;
	u8 hdr;

	for (uclass_first_device(UCLASS_PCI, &dev); dev;
	     uclass_next_device(&dev)) {
		/*
		 * PCI uclass 里可能存在尚未 bind 完整的占位设备（plat 为空），
		 * dm_pci_get_bdf() 会直接解引用它 -> data abort。这里先跳过。
		 */
		if (!dev_get_uclass_plat(dev))
			continue;
		if (dm_pci_read_config8(dev, PCI_HEADER_TYPE, &hdr))
			continue;
		if ((hdr & 0x7f) == PCI_HEADER_TYPE_BRIDGE)
			continue;

		if (dm_pci_read_config16(dev, PCI_VENDOR_ID, &vid) ||
		    dm_pci_read_config16(dev, PCI_DEVICE_ID, &did))
			continue;
		if (dm_pci_read_config32(dev, PCI_CLASS_REVISION, &cls_rev))
			cls_rev = 0;

		printf("pcie: %s %04x:%04x (class 0x%02x)\n",
		       rkweb_pci_class_name(cls_rev >> 24), vid, did,
		       (u32)(cls_rev >> 24));
	}
}
#else
static void rkweb_pci_report(void) { }
#endif

/*
 * PCIe 主控的 compatible 每个 SoC 都不一样，而 DM 扫描阶段这些节点不会自己
 * 绑进 UCLASS_PCI（见下面 UCLASS_NVME 里的说明），只能按 compatible 手动找。
 * 少列一个，那个 SoC 上的 M.2/NVMe 就永远刷不出来：
 *   rk3568 / rk3576 : rockchip,rk3568-pcie / rockchip,rk3576-pcie
 *   rk3588          : rockchip,rk3588-pcie
 *
 * SPL 里没有 PCI，这张表只在 U-Boot 本体用得上；不 gate 住，
 * SPL 会报 -Werror=unused-const-variable。
 */
#if CONFIG_IS_ENABLED(PCI)
static const char *const rkweb_pcie_compat[] = {
	"rockchip,rk3568-pcie",
	"rockchip,rk3576-pcie",
	"rockchip,rk3588-pcie",
};
#endif

/*
 * 本次启动是否已经完整探测过一轮（boot order 或上一次本函数做的）。
 *
 * 网页起来时的目标列表只要枚举现成的块设备就够了：没插盘时再跑一次
 * "usb reset"（三条总线重新枚举）+ "pci enum / nvme scan"（没接设备的那条
 * 控制器再白等 500ms 重训），实测多花三四秒，日志里还会再刷一遍
 * "pcie@fe280000: no pcie device"。
 */
static bool g_scanned;

void rkweb_note_scan(void)
{
	g_scanned = true;
}

/* 网页「重新扫描设备」：清缓存，真去再探一遍（后插的 U 盘靠这条） */
void rkweb_target_rescan(void)
{
	g_scanned = false;
	rkweb_target_scan(NULL);
}

void rkweb_target_scan(const char *only)
{
	struct rkweb *w = &g_rkweb;
	struct udevice *dev;
	struct {
		struct udevice *parent;
		int devnum;
		int hwpart;
		u16 vendor;	/* PCI vid，非 PCI 类为 0 */
		u16 device;	/* PCI did，非 PCI 类为 0 */
		u64 bytes;	/* 容量，PCI 兜底去重指纹 */
	} seen[RKWEB_MAX_TARGETS];
	int i, nseen = 0, usb_seq = 0;
	bool repeat = (!only && g_scanned);


	w->ntgt = 0;
	w->self = -1;

	/* let every enabled interface enumerate its media once */
	if (repeat)
		puts("rkweb: 本次启动已探测过，只枚举现有块设备\n");

	for (i = 0; i < ARRAY_SIZE(ifaces) && !repeat; i++) {
		int ret;

		if (!rkweb_scan_want(ifaces[i].name, only) &&
		    !(ifaces[i].cls == UCLASS_SCSI &&
		      rkweb_scan_want("ufs", only)))
			continue;
#if CONFIG_IS_ENABLED(PCI)
		/*
		 * DM 扫描阶段没有把 pcie 节点绑进 UCLASS_PCI（节点 enabled、
		 * 驱动也链接进 u-boot，但 uclass 是空表）。uclass_get_device_by_ofnode
		 * 只在已绑定时可用，这里直接調 lists_bind_fdt 手动绑定，
		 * 再把 bind / probe 两步的返回码都打出来。
		 */
		if (ifaces[i].cls == UCLASS_NVME) {
			struct udevice *bus, *dev;
			ofnode node;
			int npci = 0;
			int c;

			uclass_probe_all(UCLASS_PHY);
			uclass_probe_all(UCLASS_REGULATOR);

			for (c = 0; c < ARRAY_SIZE(rkweb_pcie_compat); c++) {
				for (node = ofnode_by_compatible(ofnode_null(),
								 rkweb_pcie_compat[c]);
				     ofnode_valid(node);
				     node = ofnode_by_compatible(node,
								 rkweb_pcie_compat[c])) {
					int br;

					if (!ofnode_is_enabled(node)) {
						printf("rkweb: pcie %s disabled, skip\n",
						       ofnode_get_name(node));
						continue;
					}
					dev = NULL;
					/*
					 * 早期 DM 全树扫描可能已经把该 pcie 节点 bind 进
					 * uclass；lists_bind_fdt 本身不查重，再次绑定会得到
					 * 第二个 controller，各自 post_probe 枚举一遍总线，同一
					 * 块 NVMe 就会出现 nvme#0 / nvme#1 两个实例。先按 ofnode
					 * 查已有设备，命中则直接复用，不再重复绑定。
					 */
					if (device_find_global_by_ofnode(node, &dev))
						dev = NULL;
					if (!dev) {
						br = lists_bind_fdt(gd->dm_root, node, &dev,
								    NULL, false);
						printf("rkweb: pcie %s bind -> %d dev %s\n",
						       ofnode_get_name(node), br,
						       dev ? dev->name : "(null)");
					} else {
						br = 0;
						printf("rkweb: pcie %s already bound: %s\n",
						       ofnode_get_name(node), dev->name);
					}
					if (dev)
						printf("rkweb: pcie %s probe -> %d\n",
						       dev->name, device_probe(dev));
				}
			}
			for (uclass_first_device(UCLASS_PCI, &bus); bus;
			     uclass_next_device(&bus)) {
				int pr = device_probe(bus);

				npci++;
				printf("rkweb: pci dev %s probe %d\n",
				       bus->name, pr);
			}
			printf("rkweb: pci dev(s) %d\n", npci);

			/* dump PCI windows for BAR mapping diagnostics */
			for (uclass_first_device(UCLASS_PCI, &bus); bus;
			     uclass_next_device(&bus)) {
				struct pci_controller *hose = dev_get_uclass_priv(bus);
				int ri;

				if (!hose)
					continue;
				for (ri = 0; ri < hose->region_count; ri++) {
					struct pci_region *r = &hose->regions[ri];
					const char *t =
						(r->flags & PCI_REGION_IO) ? "io" :
						(r->flags & PCI_REGION_PREFETCH) ? "mem-pf" : "mem";
					printf("rkweb: %s region%d [%s] bus 0x%llx phys 0x%llx "
					       "size 0x%llx\n", bus->name, ri, t,
					       (u64)r->bus_start, (u64)r->phys_start,
					       (u64)r->size);
				}
			}
		}
#endif
		if (!ifaces[i].probe)
			continue;
		printf("rkweb: scan %s: %s\n", ifaces[i].name,
		       ifaces[i].probe);
		ret = run_command(ifaces[i].probe, 0);
		printf("rkweb: scan %s -> ret %d\n", ifaces[i].name, ret);
	}

	if (!only)
		g_scanned = true;

	uclass_first_device(UCLASS_BLK, &dev);
	while (dev && w->ntgt < RKWEB_MAX_TARGETS) {
		struct blk_desc *desc = dev_get_uclass_plat(dev);
		const char *name = desc ? rkweb_iface_name(desc->uclass_id) : NULL;

		if (name && !strcmp(name, "scsi") && rkweb_blk_is_ufs(dev))
			name = "ufs";

		/*
		 * UFS 只有 LUN0 是用户数据区（这块 SAMSUNG 是 119 GiB）；
		 * LUN1..3 是 UFS 规范里的 well-known LUN（4/8 MiB，给 Boot/诊断用），
		 * 不是盘，不要当成 ufs1..ufs3 列出来。
		 */
		if (desc && name && !strcmp(name, "ufs") && desc->lun != 0) {
			uclass_next_device(&dev);
			continue;
		}

		if (desc && name && desc->lba && rkweb_scan_want(name, only)) {
			struct udevice *pdev = dev_get_parent(dev);
			const char *pname = pdev ? pdev->name : "?";
			bool dup = false;
			int k, idnum = desc->devnum;
			u64 nbytes = (u64)desc->lba * desc->blksz;
			u16 pv = 0, pd = 0;

#if CONFIG_IS_ENABLED(PCI)
			/*
			 * NVMe 控制器本身就是 PCI child，其 parent plat 存的是
			 * pci_child_plat。取 vid:did 作为兜底去重指纹：总线被重复
			 * 枚举时，同一物理盘会绑成两个控制器实例（nvme#0/#1），
			 * 父指针和 devnum 都不同，靠上面的父指针键判不出来，但
			 * vid:did 与容量完全一致。
			 */
			if (desc->uclass_id == UCLASS_NVME && pdev) {
				struct pci_child_plat *pp =
					dev_get_parent_plat(pdev);

				if (pp) {
					pv = pp->vendor;
					pd = pp->device;
				}
			}
#endif

			/*
			 * 去重键：MMC 的 devnum 是控制器序号、每个控制器唯一，按
			 * devnum+hwpart 判重即可（同一控制器在 DM 里可能出现两个
			 * 设备实例）；USB/NVMe/SCSI 的 devnum 每块盘都从 0 起，仍需
			 * 带上父设备指针，避免把第二块及以后的盘误判成重复。
			 */
			for (k = 0; k < nseen; k++) {
				if (seen[k].devnum != desc->devnum ||
					seen[k].hwpart != desc->hwpart)
					continue;
				if (desc->uclass_id == UCLASS_MMC ||
					seen[k].parent == pdev) {
					dup = true;
					break;
				}
			}

			/* PCI/NVMe 兜底：同 vid:did 且容量相同，视为重复实例 */
			if (!dup && pv) {
				for (k = 0; k < nseen; k++) {
					if (seen[k].vendor == pv &&
					    seen[k].device == pd &&
					    seen[k].bytes == nbytes) {
						dup = true;
						break;
					}
				}
			}

			/*
			 * 生成唯一 id。devnum 不保证跨设备唯一：NVMe 每块盘的命名空间号
			 * 都从 1 开始，USB 每块盘的 LUN 都是 0，两块盘会拼出同一个 id。
			 * 这里从 devnum 起找一个没被占用的序号；USB 从独立计数器起算。
			 */
			if (!dup) {
				char tid[RKWEB_ID_LEN];

				if (desc->uclass_id == UCLASS_USB)
					idnum = usb_seq;
				for (;;) {
					int used = 0;

					snprintf(tid, sizeof(tid), "%s%d", name, idnum);
					for (k = 0; k < w->ntgt; k++)
						if (!strcmp(w->tgt[k].id, tid)) {
							used = 1;
							break;
						}
					if (!used)
						break;
					idnum++;
				}
				if (desc->uclass_id == UCLASS_USB)
					usb_seq = idnum + 1;
			}

			printf("rkweb: blk %s dev=%p parent %s(%p) devnum %d lba %llu hwpart %d%s\n",
			       dev->name, dev, pname, pdev, desc->devnum,
			       (unsigned long long)desc->lba, desc->hwpart,
			       dup ? " (duplicate, ignored)" : "");

			if (dup) {
				uclass_next_device(&dev);
				continue;
			}
			if (nseen < RKWEB_MAX_TARGETS) {
				seen[nseen].parent = pdev;
				seen[nseen].devnum = desc->devnum;
				seen[nseen].hwpart = desc->hwpart;
				seen[nseen].vendor = pv;
				seen[nseen].device = pd;
				seen[nseen].bytes = nbytes;
				nseen++;
			}

			rkweb_target_add(&w->tgt[w->ntgt], desc, name, pname, idnum);
			printf("rkweb: target %s  %llu MiB  blksz %lu\n",
			       w->tgt[w->ntgt].id, w->tgt[w->ntgt].bytes >> 20,
			       desc->blksz);
			w->ntgt++;
		}
		uclass_next_device(&dev);
	}

	for (i = 0; i < w->ntgt; i++) {
		const char *id = w->tgt[i].id;
		size_t n = strlen(w->self_id);

		if (!strcmp(id, w->self_id) ||
		    (!strncmp(id, w->self_id, n) && id[n] == '@')) {
			w->self = i;
			break;
		}
	}
	if (w->self < 0)
		printf("rkweb: self %s not present, protection by offset only\n",
		       w->self_id);
	if (!w->ntgt)
		printf("rkweb: no writable block device found\n");

	/* 顺带把 PCIe 上枚举到的设备报一行（没有就是空，链接阶段已报 no pcie device） */
	rkweb_pci_report();
}

int rkweb_target_index(const char *id)
{
	struct rkweb *w = &g_rkweb;
	int i;

	if (!id || !id[0])
		return -1;
	for (i = 0; i < w->ntgt; i++)
		if (!strcmp(w->tgt[i].id, id))
			return i;
	return -1;
}

struct blk_desc *rkweb_target_desc(int idx)
{
	struct rkweb *w = &g_rkweb;

	if (idx < 0 || idx >= w->ntgt)
		return NULL;

	return w->tgt[idx].desc;
}

/*
 * 按需把 SPI NOR 加进目标列表。
 *
 * NOR 的 blk 设备是 sf_probe.c 里
 *   blk_create_devicef(udev, "mtd_blk", "blk", UCLASS_MTD, ...)
 * 建出来的，desc->uclass_id 是 UCLASS_MTD；而目标列表只遍历 UCLASS_BLK，
 * 所以 NOR 从来不在 w->tgt[] 里，self_id（mmc0）在这块板子上又不存在
 * （U-Boot 自己就在 NOR 上）。结果是网页“Uboot 升级”一进来就
 * 404 boot device not found 并把连接关掉，浏览器那边上传被打断，
 * 只看到“连接中断：板卡可能仍在写入”。
 *
 * 这里只在真的要用的时候把它补进去，不去动常规扫描，免得网页刷盘页
 * 多出一个 32 MiB 的 NOR 目标被误选。
 */
int rkweb_target_ensure_mtd(void)
{
	struct rkweb *w = &g_rkweb;
	struct blk_desc *found = NULL;
	struct udevice *dev;
	int i;

	for (i = 0; i < w->ntgt; i++)
		if (w->tgt[i].cls == UCLASS_MTD)
			return i;

	/*
	 * 不能按 devnum 找。sf_probe.c 建这个块设备用的是
	 *   blk_create_devicef(udev, "mtd_blk", "blk", UCLASS_MTD,
	 *                      BLK_MTD_SPI_NOR, 512, 0, &bdev)
	 * 也就是 desc->devnum = BLK_MTD_SPI_NOR = 2，不是 0。
	 * 之前用 blk_get_devnum_by_uclass_id(UCLASS_MTD, 0) 永远拿到 NULL，
	 * /api/uboot 依旧回 404 并把连接关掉，网页那边就一直是
	 * “连接中断：板卡可能仍在写入”。这里直接遍历 UCLASS_BLK 按
	 * desc->uclass_id 认设备，不依赖 devnum 的具体取值。
	 */
	uclass_first_device(UCLASS_BLK, &dev);
	while (dev) {
		struct blk_desc *desc = dev_get_uclass_plat(dev);

		if (desc && desc->uclass_id == UCLASS_MTD && desc->blksz) {
			if (desc->lba) {
				found = desc;
				break;
			}
			printf("rkweb: SPI NOR 块设备没有容量信息（lba=0, devnum %d）\n",
			       desc->devnum);
		}
		uclass_next_device(&dev);
	}

	if (!found) {
		/* 本构建没开 CONFIG_MTD_BLK，NOR 本来就没有块设备，走 spi_flash 直写 */
		printf("rkweb: SPI NOR 无块设备（CONFIG_MTD_BLK 未开），用 spi_flash 直写\n");
		return -ENODEV;
	}
	if (w->ntgt >= RKWEB_MAX_TARGETS)
		return -ENOSPC;

	rkweb_target_add(&w->tgt[w->ntgt], found, "spi", "spi-nor", 0);
	w->tgt[w->ntgt].hidden = true;
	printf("rkweb: target %s %llu MiB（SPI NOR，仅用于升级 U-Boot，不进下拉框）\n",
	       w->tgt[w->ntgt].id, w->tgt[w->ntgt].bytes >> 20);

	return w->ntgt++;
}

static u64 rkweb_region_end(const struct rkweb_region *r)
{
	return r->off + r->len;
}

bool rkweb_region_hit(u64 off, u64 len)
{
	struct rkweb *w = &g_rkweb;
	int i;

	for (i = 0; i < w->nregions; i++) {
		const struct rkweb_region *r = &w->region[i];

		if (off < rkweb_region_end(r) && r->off < off + len)
			return true;
	}
	return false;
}

/* first protected span inside [from, end), clamped */
bool rkweb_region_next(u64 from, u64 end, u64 *start, u64 *stop)
{
	struct rkweb *w = &g_rkweb;
	bool found = false;
	u64 best = 0;
	int i;

	for (i = 0; i < w->nregions; i++) {
		const struct rkweb_region *r = &w->region[i];
		u64 s = max(from, r->off);
		u64 e = min(end, rkweb_region_end(r));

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

static int jcat(char *buf, int len, int pos, const char *fmt, ...)
{
	va_list args;
	int n;

	if (pos >= len)
		return len;
	va_start(args, fmt);
	n = vsnprintf(buf + pos, len - pos, fmt, args);
	va_end(args);
	if (n < 0)
		return pos;
	return pos + n < len ? pos + n : len;
}

/* dtb 里的 model，按板级 dts 定义的名字显示；env rkweb_name 可覆盖 */
static const char *rkweb_board_name(void)
{
	static char buf[64];
	const char *s = env_get("rkweb_name");
	size_t n;

	if (s && *s)
		return s;

	s = ofnode_read_string(ofnode_path("/"), "model");
	if (!s || !*s)
		return "DC A588";

	/*
	 * 原厂 model 常是 "Rockchip RK3588 TOYBRICK LP4 X10 Board" 这种长串，
	 * 网页标题和大屏都放不下，统一去掉 "Rockchip " 前缀和 " Board" 后缀。
	 */
	while (!strncmp(s, "Rockchip ", 9))
		s += 9;
	strlcpy(buf, s, sizeof(buf));
	n = strlen(buf);
	if (n > 6 && !strcmp(buf + n - 6, " Board"))
		buf[n - 6] = 0;
	if (!buf[0])
		return "unknown";
	return buf;
}

/*
 * RK3588 的 gd->ram_size 只统计低位可用窗口（0x0–0xF0000000），高位 bank
 * 不在里面，8 GB 板会显示成 3.8 GB。
 *
 * 不能在这里调 uclass_first_device(UCLASS_RAM) 去拿 ram_info：那会临时 probe
 * dmc_rk3588，而它依赖的 PMUGRF syscon 在这个时点拿不到，
 * priv->pmugrf 为 NULL，rockchip_sdram_size() 直接空指针崩掉。
 * 这里改成直接读 PMU1GRF（syscon@fd58a000）的 os_reg[2]/os_reg[4]，
 * 和驱动 probe 时算的是一回事：两个通道相加就是整机容量。
 *
 * 这段地址只在 RK3588 上有效：rk3568 的 PMU_GRF 在 0xfdc20000，寄存器排布也不
 * 一样，0xfd58a000 在那颗片子上是空的，读下去会吃一个 data abort。别的 SoC
 * 走 gd->bd->bi_dram[] / gd->ram_size，SPL 的 DDR 初始化已经填好了。
 */
#define RK3588_PMU1GRF_BASE	0xfd58a000UL
#define RK3588_OS_REG2_OFF	0x208	/* os_reg[2] */
#define RK3588_OS_REG4_OFF	0x210	/* os_reg[4] */

unsigned long rkweb_ram_mb(void)
{
	const char *env = env_get("rkweb_ram_mb");
	size_t sz = 0;
	int i;

	if (env && *env)
		return simple_strtoul(env, NULL, 10);

#if CONFIG_IS_ENABLED(ROCKCHIP_RK3588)
	sz = rockchip_sdram_size(RK3588_PMU1GRF_BASE + RK3588_OS_REG2_OFF) +
	     rockchip_sdram_size(RK3588_PMU1GRF_BASE + RK3588_OS_REG4_OFF);

	debug("rkweb: dram reg2=%08x reg4=%08x size=%zu\n",
	      readl((void *)(RK3588_PMU1GRF_BASE + RK3588_OS_REG2_OFF)),
	      readl((void *)(RK3588_PMU1GRF_BASE + RK3588_OS_REG4_OFF)), sz);
#endif

	if (!sz) {
		for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++)
			sz += gd->bd->bi_dram[i].size;
#if CONFIG_IS_ENABLED(BIDRAM)
		/*
		 * 4G 以上的内存（RK3576 8G 板的高位 bank）不在 bi_dram[] 里：
		 * SPL 把它放在 plat_bidram 的 base_u64/size_u64，要等
		 * bidram_append_size() 才算进来。不加这一项 8G 板只显示 3G。
		 */
		sz += bidram_append_size();
#endif
	}
	if (!sz)
		sz = gd->ram_size;

	return (unsigned long)(sz >> 20);
}

int rkweb_targets_json(char *buf, int len)
{
	struct rkweb *w = &g_rkweb;
	int i, j, pos = 0, first = 1;

	pos = jcat(buf, len, pos,
		   "{\"version\":\"%s\",\"ip\":\"%s\",\"allow_full\":%d,"
		   "\"running\":%d,\"model\":\"%s\",\"ram_mb\":%lu,"
		   "\"uboot\":\"%s\",\"author\":\"CAI & NateF\",\"mac\":\"%s\","
		   "\"targets\":[",
		   RKWEB_VERSION, w->ip, w->allow_full, w->running,
		   rkweb_board_name(), rkweb_ram_mb(),
		   U_BOOT_VERSION,
		   env_get("ethaddr") ? env_get("ethaddr") : "");

	for (i = 0; i < w->ntgt; i++) {
		const struct rkweb_target *t = &w->tgt[i];

		/* 隐藏项（SPI NOR）不列给页面，但内部仍可用作升级 U-Boot 的目标 */
		if (t->hidden)
			continue;
		if (!first)
			pos = jcat(buf, len, pos, ",");
		first = 0;
		pos = jcat(buf, len, pos,
			   "{\"id\":\"%s\",\"label\":\"%s\",\"bytes\":%llu,"
			   "\"self\":%d,\"pdev\":\"%s\",\"skip\":[",
			   t->id, t->label, t->bytes, w->self == i, t->pname);
		/*
		 * 保护区说的是“引导器所在地”那块盘。别的盘上没有引导器，
		 * 把它们一起报给页面，前端就会以为写 U 盘也会覆盖当前 U-Boot
		 * （之前整盘写 U 盘会弹“会覆盖 U-Boot”的确认框，日志也乱报）。
		 */
		if (w->self == i) {
			for (j = 0; j < w->nregions; j++) {
				pos = jcat(buf, len, pos, "%s[%llu,%llu]",
					   j ? "," : "",
					   w->region[j].off, w->region[j].len);
			}
		}
		pos = jcat(buf, len, pos, "]}");
	}
	pos = jcat(buf, len, pos, "]}");

	return pos;
}
