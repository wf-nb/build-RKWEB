// SPDX-License-Identifier: GPL-2.0+
/*
 * DC-A588 (RK3588) board support for the U-Boot web flasher.
 *
 * The board keeps the stock Rockchip boot flow ("boot_android") and adds a
 * short interrupt window that drops into the built-in HTTP flasher.
 */

#include "rkweb.h"
#include <common.h>
#include <command.h>
#include <console.h>
#include <dm.h>
#include <dm/uclass.h>
#include <dm/ofnode.h>
#include <asm/gpio.h>
#include <power/regulator.h>
#include <env.h>
#include <i2c.h>
#include <part.h>
#include <stdio.h>
#include <stdio_dev.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <usb.h>
#include <button.h>
#include <dwc3-uboot.h>
#include <rockusb.h>
#include <asm/io.h>
#include <mapmem.h>
#include <image.h>
#include <u-boot/crc.h>
#include <asm/byteorder.h>
#include <linux/usb/phy.h>
#include <linux/usb/phy-rockchip-usbdp.h>
#include <linux/input.h>

DECLARE_GLOBAL_DATA_PTR;

#define RKDEV_WAIT_MS		3000
#define RKDEV_PWRKEY_HOLD_MS	2000
#define RKDEV_MENU_CONFIRM_MS	1000	/* 菜单里按住这么久算确认 */
#define RKDEV_BOOT_PART		"misc"
#define RKDEV_BCB_CMD_RECOVERY	"boot-recovery"
#define RKDEV_BCB_CMD_NORMAL	""
#define RKDEV_BCB_CMD_LOADER	"bootloader"
#define RKDEV_BCB_CMD_LOADER_ALT	"loader"

#ifdef CONFIG_USB_DWC3
#define CRU_BASE		0xfd7c0000
#define CRU_SOFTRST_CON42	0x0aa8
#define U3PHY_BASE		0xfed80000

static struct dwc3_device dwc3_device_data = {
	.maximum_speed = USB_SPEED_SUPER,
	.base = 0xfc000000,
	.dr_mode = USB_DR_MODE_PERIPHERAL,
	.hsphy_mode = USBPHY_INTERFACE_MODE_UTMIW,
	.index = 0,
	.dis_u2_susphy_quirk = 1,
	.dis_u1u2_quirk = 1,
};

#if defined(CONFIG_CMD_ROCKUSB)
int rkusb_dev_bind_to_udc_data(struct udevice *dev)
{
	if (IS_ERR_OR_NULL(dev))
		return -EINVAL;

	dwc3_device_data.dev = dev;

	return 0;
}

bool rkusb_usb3_capable(void)
{
	return true;
}
#endif

static void usb_reset_otg_controller(void)
{
	writel(0x00100010, CRU_BASE + CRU_SOFTRST_CON42);
	mdelay(1);
	writel(0x00100000, CRU_BASE + CRU_SOFTRST_CON42);
	mdelay(1);
}

int board_usb_init(int index, enum usb_init_type init)
{
	u32 ret = 0;

	usb_reset_otg_controller();

	ret = rockchip_u3phy_uboot_init(U3PHY_BASE);
	if (ret) {
		rkusb_force_to_usb2(true);
		dwc3_device_data.maximum_speed = USB_SPEED_HIGH;
	}

	return dwc3_uboot_init(&dwc3_device_data);
}

int board_usb_cleanup(int index, enum usb_init_type init)
{
	dwc3_uboot_exit(index);
	return 0;
}
#endif /* CONFIG_USB_DWC3 */

/* ------------------------------------------------------------------ */
/* Android bootloader control block (BCB) in the misc partition        */
/* ------------------------------------------------------------------ */

struct rkdev_bcb {
	char command[32];
	char status[32];
	char recovery[768];
	char stage[32];
	char reserved[1184];
};

static int rkdev_bcb_write(const char *command)
{
	struct blk_desc *dev_desc;
	struct disk_partition info;
	struct rkdev_bcb *bcb;
	int ret;

	dev_desc = blk_get_dev("mmc", 0);
	if (!dev_desc)
		return -ENODEV;
	if (part_get_info_by_name_strict(dev_desc, RKDEV_BOOT_PART, &info) < 0)
		return -ENOENT;

	bcb = malloc(sizeof(*bcb));
	if (!bcb)
		return -ENOMEM;
	memset(bcb, 0, sizeof(*bcb));
	strlcpy(bcb->command, command, sizeof(bcb->command));

	ret = blk_dwrite(dev_desc, info.start, 4, bcb);
	free(bcb);

	return ret == 4 ? 0 : -EIO;
}

/* 读出 misc 分区里的 command，失败时把 out 置空 */
static int rkdev_bcb_read(char *cmd, size_t n)
{
	struct blk_desc *dev_desc;
	struct disk_partition info;
	struct rkdev_bcb *bcb;
	int ret;

	if (!cmd || n < 1)
		return -EINVAL;
	cmd[0] = 0;

	dev_desc = blk_get_dev("mmc", 0);
	if (!dev_desc)
		return -ENODEV;
	if (part_get_info_by_name_strict(dev_desc, RKDEV_BOOT_PART, &info) < 0)
		return -ENOENT;

	bcb = malloc(sizeof(*bcb));
	if (!bcb)
		return -ENOMEM;
	ret = blk_dread(dev_desc, info.start, 4, bcb);
	if (ret != 4) {
		free(bcb);
		return -EIO;
	}
	bcb->command[sizeof(bcb->command) - 1] = 0;
	strlcpy(cmd, bcb->command, n);
	free(bcb);

	return 0;
}

/* 设置项：从系统里 reboot loader 时是否由 rkweb 接管，默认打开 */
static bool rkdev_reboot_loader_on(void)
{
	const char *v = env_get("rkweb_reboot_loader");

	return !v || *v != '0';
}

/*
 * reboot loader 走的是 boot mode 寄存器（不是 misc 的 BCB）：系统重启时
 * 把寄存器写成 BOOT_LOADER，U-Boot 的 setup_boot_mode() 认出来就直接
 * run_command("download") 进 rockusb，根本轮不到 bootcmd 里的 rkdevboot。
 * 所以在 setup_boot_mode() 那个分支上挂这个钩子，开关打开就把这单接过来，
 * 让流程继续往下走，由 rkdevboot 进网页刷机。
 */
int rkdev_loader_grab(void)
{
	if (!rkdev_reboot_loader_on())
		return 0;

	printf("rkweb: reboot loader request taken over -> web flasher\n");
	env_set("rkweb_force_web", "1");

	return 1;
}

/* ------------------------------------------------------------------ */
/* boot menu                                                           */
/* ------------------------------------------------------------------ */

#define RKDEV_KEY_NONE		0
#define RKDEV_KEY_WEB		1
#define RKDEV_KEY_RECOVERY	2
#define RKDEV_KEY_SHELL		3	/* Ctrl+C：不刷机，直接进命令行 */

/* 设置项：电源键长按进网页刷机，默认打开，rkweb_pwrkey=0 关掉 */
static bool rkdev_pwrkey_on(void)
{
	const char *v = env_get("rkweb_pwrkey");

	return !v || *v != '0';
}

#ifdef CONFIG_BUTTON
#if CONFIG_IS_ENABLED(DM_I2C)
/*
 * PWR 键接在 RK806 PMIC 的 PWRON 引脚上（不在任何 gpio 上）。RK806 把
 * PWRON 的边沿锁存到 INT_STS0(0x77)：bit0=PWRON_FALL(按下)、
 * bit1=PWRON_RISE(松开)，写 1 清对应位。这里直接走 DM I2C 轮询状态位，
 * 把两个边沿还原成“当前是否按着”，不去 probe rk8xx 驱动 —— 那个驱动
 * 初始化时会改写 PWRON_KEY(0x76) 的长按关机配置，不能碰。
 */
#define RKDEV_RK806_I2C_BUS	1
#define RKDEV_RK806_ADDR	0x23
#define RKDEV_RK806_INT_STS0	0x77
#define RKDEV_RK806_INT_MSK0	0x78
#define RKDEV_RK806_PWRON_FALL	BIT(0)
#define RKDEV_RK806_PWRON_RISE	BIT(1)

static struct udevice *rkdev_pmic_chip;
static int rkdev_pmic_down = -1;	/* -1 未初始化 / 0 松开 / 1 按下 */

static int rkdev_pmic_pwrkey_state(void)
{
	static bool pmic_warned;
	u8 sts, msk, clr;
	int ret;

	if (!rkdev_pmic_chip) {
		struct udevice *bus;

		ret = uclass_get_device_by_seq(UCLASS_I2C,
					       RKDEV_RK806_I2C_BUS, &bus);
		if (!ret)
			ret = i2c_get_chip(bus, RKDEV_RK806_ADDR, 1,
					   &rkdev_pmic_chip);
		if (ret) {
			rkdev_pmic_chip = NULL;
			if (!pmic_warned) {
				pmic_warned = true;
				debug("rkweb: RK806 not found on i2c%d (%d)\n",
				      RKDEV_RK806_I2C_BUS, ret);
			}
			return -1;
		}

		/* 打开 PWRON 按下/松开两个中断源，保证状态位会锁存 */
		if (!dm_i2c_read(rkdev_pmic_chip, RKDEV_RK806_INT_MSK0,
				 &msk, 1)) {
			msk &= ~(RKDEV_RK806_PWRON_FALL |
				 RKDEV_RK806_PWRON_RISE);
			dm_i2c_write(rkdev_pmic_chip, RKDEV_RK806_INT_MSK0,
				     &msk, 1);
		}
		printf("rkweb: PWR key on RK806 pmic (i2c%d@0x%02x)\n",
		       RKDEV_RK806_I2C_BUS, RKDEV_RK806_ADDR);
	}

	ret = dm_i2c_read(rkdev_pmic_chip, RKDEV_RK806_INT_STS0, &sts, 1);
	if (ret)
		return -1;

	clr = sts & (RKDEV_RK806_PWRON_FALL | RKDEV_RK806_PWRON_RISE);

	if (rkdev_pmic_down < 0) {
		/*
		 * 第一次读只认“按下沿还在、松开沿没来”= 按键从上电起一直被
		 * 按着；两个沿都有说明开机那一下早就松了，清掉重新计。
		 */
		rkdev_pmic_down = (clr & RKDEV_RK806_PWRON_FALL) &&
				  !(clr & RKDEV_RK806_PWRON_RISE);
	} else {
		if (clr & RKDEV_RK806_PWRON_FALL)
			rkdev_pmic_down = 1;
		if (clr & RKDEV_RK806_PWRON_RISE)
			rkdev_pmic_down = 0;
	}

	/* W1C：把看到的边沿位写回去清掉，避免下一轮重复计 */
	if (clr)
		dm_i2c_write(rkdev_pmic_chip, RKDEV_RK806_INT_STS0, &clr, 1);

	return rkdev_pmic_down;
}
#else
static int rkdev_pmic_pwrkey_state(void)
{
	return -1;
}
#endif

/*
 * 电源键的引脚状态：1 按下 / 0 松开 / -1 这块板没有可用的电源键。
 *
 * 首选 dt 的 /gpio-keys/power（GPIO 电平）；没有这个节点时改问 RK806 的
 * PWRON 状态位（这块 GGBond 底板就是这种接法），返回值语义相同。
 *
 * 不能用 button_is_on(KEY_POWER) 顶替：板上 loader 键（adc-keys）的按键码
 * 也是 116，分不出按的是哪一颗，而两颗键的行为不一样 —— loader 键按一下
 * 就走（web / rockusb / maskrom 由 rkweb_key_mode 定），电源键要按满
 * RKDEV_PWRKEY_HOLD_MS 才算数。dt 里电源键是 ACTIVE_LOW，极性由
 * gpio_request_by_name() 按节点里 gpio flag 解出来。
 */
static int rkdev_pwrkey_state(void)
{
	static struct gpio_desc desc;
	static bool probed;
	ofnode node;

	if (!probed) {
		probed = true;
		node = ofnode_path("/gpio-keys/power");
		if (!ofnode_valid(node) ||
		    gpio_request_by_name_nodev(node, "gpios", 0, &desc,
						GPIOD_IS_IN))
			desc.dev = NULL;
	}

	if (!desc.dev)
		return rkdev_pmic_pwrkey_state();

	return dm_gpio_get_value(&desc) > 0 ? 1 : 0;
}

/*
 * 直接进 MaskROM：往 PMU 写 BROM 标志再复位，BootROM 起来就是 MaskROM，
 * 不用再拆机短接 NOR 触点。按住键通电 -> 键还按着 -> 进。
 */
static void rkdev_goto_maskrom(void)
{
	mdelay(400);
	if (!button_is_on(KEY_POWER)) {
		printf("rkweb: key released early, stay in web flasher\n");
		return;
	}
	printf("rkweb: -> MaskROM (write BROM flag + reset)\n");
	writel(0xEF08A53C, (void *)CONFIG_ROCKCHIP_BOOT_MODE_REG);
	mdelay(100);
	do_reset(NULL, 0, 0, NULL);
}

/* 启动项菜单，定义在 rkdev_boot_class() 之后（上游） */
static int rkdev_boot_menu(void);

/* loader 键按下：按 rkweb_key_mode 决定去 web / rockusb / maskrom / 菜单 */
static int rkdev_loader_key(void)
{
	const char *km = env_get("rkweb_key_mode");

printf("rkweb: loader key pressed (mode=%s)\n", km && *km ? km : "web");

	/* rkweb_key_mode=menu：短按也直接进启动项菜单（上游） */
	if (km && !strcmp(km, "menu")) {
		printf("rkweb: -> boot menu\n");
		return rkdev_boot_menu();
	}

	/*
	 * 这块板子只有一个可用键（dts 里 volume-up 被改成 KEY_POWER），
	 * 按住它的场景绝大多数是“我要刷机”，不是“我要 MaskROM”。
	 * 所以缺省走网页刷机；MaskROM 必须显式选（env rkweb_key_mode=rom，
	 * 设置页「按键模式」里也能改），免得随手一按就把板子踢进 ROM 下载态、
	 * 还得重新上电才能回来。
	 */
	if (!km || !*km || !strcmp(km, "web")) {
		printf("rkweb: -> web flasher\n");
		return RKDEV_KEY_WEB;
	}
	if (!strcmp(km, "rom")) {
		rkdev_goto_maskrom();
		return RKDEV_KEY_WEB;
	}
#ifdef CONFIG_CMD_ROCKUSB
	if (!strcmp(km, "loader")) {
		printf("rkweb: -> rockusb loader mode\n");
		run_command("rockusb 0 mmc 0", 0);
	}
#else
	printf("rkweb: rockusb 不在本构建里，回到网页刷机\n");
#endif
	return RKDEV_KEY_WEB;
}
#endif /* CONFIG_BUTTON */

#ifdef CONFIG_USB_KEYBOARD
/* 从 USB 键盘队列里取一个字节，最多等 ms 毫秒，超时返回 -1 */
static int rkdev_kbd_getc(struct stdio_dev *dev, int ms)
{
	ulong start = get_timer(0);

	while (get_timer(start) < ms) {
		if (dev->tstc(dev))
			return dev->getc(dev);
		udelay(2000);
	}

	return -1;
}
#endif

static int rkdev_poll_key(void)
{
	const char *want = env_get("rkweb_boot");
	struct stdio_dev *ksdev = NULL;
	ulong start;
	int c;
	bool __maybe_unused holding = false;
	ulong __maybe_unused hold_since = 0;

	/* 设置页里选了「重启后进网页刷机」：不等 3 秒，直接进去 */
	if (want && !strcmp(want, "web")) {
		printf("rkweb: rkweb_boot=web（电源页「重启到网页刷机」），直接进网页刷机\n");
		/* 一次性：进来就清掉，下次重启照常启动 Android */
		env_set("rkweb_boot", "android");
		env_save();
		return RKDEV_KEY_WEB;
	}

#ifdef CONFIG_BUTTON
	/* adc-keys 节点在 telpo dts 里，把 button 设备先 probe 出来 */
	uclass_probe_all(UCLASS_BUTTON);
	printf("rkweb: key state power=%d f12=%d\n",
	       button_is_on(KEY_POWER), button_is_on(KEY_F12));
#endif

#ifdef CONFIG_USB_KEYBOARD
	/*
	 * 先把键盘枚举出来，再开始等键。usb_kbd 只有注册成 stdio 之后
	 * tstc() 才读得到，如果放在等键窗口里枚举，前面的按键全白按。
	 * 默认做一次，可用 rkweb_usbkb=0 关掉，省 1～2 秒开机时间。
	 */
	{
		const char *uk = env_get("rkweb_usbkb");

		if (!uk || *uk != '0') {
			bool kbd;

			printf("rkweb: 正在扫描输入设备...\n");
			run_command("usb start", 0);
			ksdev = stdio_get_by_name("usbkbd");
			kbd = (ksdev != NULL);
			printf("rkweb: USB 键盘 %s\n",
			       kbd ? "已就绪" : "未检测到");

			/*
			 * 大屏走 U-Boot 的 8x16 ASCII 点阵，没有中文字库，
			 * 所以屏上是英文；串口那份保留中文。
			 */
			rkweb_fb_init();
			if (kbd)
				rkweb_fb_show("USB KEYBOARD READY",
					      "Tap any key, or hold POWER 2s,",
					      "to enter the web flasher",
					      "");
			else
				rkweb_fb_show("NO USB KEYBOARD FOUND",
					      "Plug a USB keyboard and power cycle,",
					      "or hold POWER 2s / tap serial key",
					      "");
		}
	}
#endif

	/* 枚举已经做完，等键窗口从现在开始 */
	printf("rkweb: any key, or hold POWER %d ms -> web flasher (%d ms)\n",
	       RKDEV_PWRKEY_HOLD_MS, RKDEV_WAIT_MS);
	start = get_timer(0);

	/*
	 * 电源键按着的时候不结束窗口：3 秒到点时要是还差几百毫秒没按满，
	 * 就这么被踢出去体验太差。
	 */
	while (holding || get_timer(start) < RKDEV_WAIT_MS) {
#ifdef CONFIG_BUTTON
		int pwr = rkdev_pwrkey_state();

		if (pwr == 1 && rkdev_pwrkey_on()) {
			ulong now = get_timer(0);

			if (!holding) {
				holding = true;
				hold_since = now;
				printf("rkweb: power key down, hold %d ms to enter web flasher\n",
				       RKDEV_PWRKEY_HOLD_MS);
			}
			if (now - hold_since >= RKDEV_PWRKEY_HOLD_MS) {
				printf("rkweb: power key held %d ms -> web flasher\n",
				       RKDEV_PWRKEY_HOLD_MS);
				return RKDEV_KEY_WEB;
			}
		} else {
			if (holding) {
				printf("rkweb: power key released before %d ms, ignored\n",
				       RKDEV_PWRKEY_HOLD_MS);
				holding = false;
			}
			/*
			 * 板上的 volume-up 在 dts 里被改成 KEY_POWER(116)，
			 * 避开 rockusb_download() 对 KEY_VOLUMEUP 的抢占。
			 * 行为完全由 rkweb_key_mode 决定，长按没有额外含义。
			 *
			 * adc-keys 在本板上空闲电压贴着阈值，会偶发误报"按住"，
			 * 一误报就把人踢进网页刷机、后面的魔术包监听/启动顺序都
			 * 走不到。所以这里的即时入口要求 adc 侧没明确报松开，
			 * 并连采两次都按下；真按住 2 秒的路径在上面 pwr 分支。
			 */
			if (button_is_on(KEY_POWER) && pwr != 0) {
				mdelay(30);
				if (button_is_on(KEY_POWER))
					return rkdev_loader_key();
			}
		}
#endif
		/*
		 * usb_kbd 虽然注册进 stdio，但只有 assign 到 stdin 的设备才
		 * 会被 tstc() 遍历；stdin 是 serial 时它永远轮不到。这里直接
		 * 调它自己的 tstc/getc。
		 */
		if (ksdev && ksdev->tstc(ksdev)) {
			int k = rkdev_kbd_getc(ksdev, 5);

			/*
			 * 功能键在 usb_kbd 里是 ESC 序列：F12 = ESC [ 2 4 ~
			 * F12 进启动项菜单，其余按键照旧直接进网页刷机。
			 */
			if (k == 0x1b) {
				int b1 = rkdev_kbd_getc(ksdev, 40);
				int b2 = rkdev_kbd_getc(ksdev, 40);
				int b3 = rkdev_kbd_getc(ksdev, 40);

				if (b1 == '[' && b2 == '2' && b3 == '4') {
#ifdef CONFIG_BUTTON
					/* 吃掉序列结尾的 '~' */
					rkdev_kbd_getc(ksdev, 40);
					printf("rkweb: usb keyboard F12 -> boot menu\n");
					return rkdev_boot_menu();
#endif
				}
			}
			printf("rkweb: usb keyboard key -> web flasher\n");
			return RKDEV_KEY_WEB;
		}
		if (!tstc()) {
			udelay(20000);
			continue;
		}
		c = getchar();
		/*
		 * Ctrl+C：不刷机，直接交还控制权，掉到 U-Boot 命令行。
		 * 本构建 bootdelay=0，autoboot 的 "CTRL+C" 窗口根本不存在，
		 * 所以这是唯一能拿到提示符的入口。
		 */
		if (c == 0x03) {
			printf("rkweb: Ctrl+C -> U-Boot 命令行\n");
			return RKDEV_KEY_SHELL;
		}
		printf("rkweb: 收到按键 0x%02x -> 网页刷机\n", (unsigned char)c);
		return RKDEV_KEY_WEB;
	}

	/* 没按键：把"正在扫描"的提示换掉，别让人以为还卡在这里 */
	rkweb_fb_show("BOOTING",
		      "No key pressed, continue boot ...", "", "");

	return RKDEV_KEY_NONE;
}


/* 设置项：所有引导都失败时是否回到 web 刷机界面，默认打开 */
static bool rkweb_boot_fallback(void)
{
	const char *v = env_get("rkweb_boot_fallback");

	return !v || *v != '0';
}

/*
 * 设置项：交棒给内核时要不要把显示关掉。
 * 默认不关 —— 走原厂 logo 无缝衔接，显示保持点亮交给内核认领。
 * rkweb_display_handoff=0 时退回老做法（交棒前关 VOP2 + HDMI PHY）。
 */
static bool rkweb_display_handoff_off(void)
{
	const char *v = env_get("rkweb_display_handoff");

	return v && *v == '0';
}

bool rkand_has_android(struct blk_desc *desc);

/* ------------------------------------------------------------------ */
/* boot order                                                          */
/*                                                                     */
/* 顺序表存在 env rkweb_order 里，逗号分隔，元素是接口类名（mmc / usb / */
/* nvme / scsi）或具体设备（mmc1、usb0）。按表逐个尝试，命中就启动，      */
/* 试不通再看下一个，全都不行才走兜底（web 刷机 或 命令行）。            */
/* ------------------------------------------------------------------ */

struct rkdev_cls {
	const char *name;
	enum uclass_id cls;
	const char *probe;
};

static const struct rkdev_cls rkdev_cls_tab[] = {
	{ "mmc",  UCLASS_MMC,  NULL },
	{ "usb",  UCLASS_USB,  "usb start" },
	{ "nvme", UCLASS_NVME, "pci enum; nvme scan" },
	{ "scsi", UCLASS_SCSI, "scsi scan" },
	{ "ufs",  UCLASS_SCSI, "scsi scan" },
};

const char *const rkdev_boot_classes[] = { "mmc", "usb", "nvme", "scsi", "ufs" };
const int rkdev_boot_nclasses = ARRAY_SIZE(rkdev_boot_classes);

/*
 * UFS 盘在 DM 里挂成 UFS 控制器（UCLASS_UFS）-> ufs_scsi（UCLASS_SCSI）-> blk，
 * blk 的 uclass_id 还是 UCLASS_SCSI，光看 desc 分不出 SATA 与 UFS，
 * 往上看两级父设备即可。
 */
static bool rkdev_blk_is_ufs(struct udevice *blk)
{
	struct udevice *scsi = dev_get_parent(blk);
	struct udevice *ufs;

	if (!scsi)
		return false;
	ufs = dev_get_parent(scsi);
	return ufs && device_get_uclass_id(ufs) == UCLASS_UFS;
}

/* "mmc" 命中整类，"mmc1" / "usb0" 只命中那一个设备 */
static const struct rkdev_cls *rkdev_cls_find(const char *tok)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rkdev_cls_tab); i++) {
		const struct rkdev_cls *c = &rkdev_cls_tab[i];
		size_t n = strlen(c->name);

		if (strncmp(tok, c->name, n))
			continue;
		if (!tok[n] || (tok[n + 1] == 0 && tok[n] >= '0' && tok[n] <= '9'))
			return c;
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 厂商镜像的 boot.scr 兜底启动                                          */
/* ------------------------------------------------------------------ */
/*
 * iStoreOS / ImmortalWrt 的 Rockchip 整盘镜像长这样：
 *   LBA64  RKNS loader，8MiB 厂商自己的 u-boot FIT，
 *   p1（ext4，卷名 kernel）= boot.scr + kernel.img + rockchip.dtb，
 *   p2 squashfs rootfs，p3 留给 overlay。
 * 它的 boot.scr 内容是"part uuid <dev>:2 → 组 bootargs → load kernel.img
 * 和 rockchip.dtb → booti"，但脚本里把设备写死成 mmc ${devnum}。
 *
 * bootstd 只认 extlinux / EFI，扫不出 bootflow（日志里就是
 * "No bootflows found"）。这里补一条兜底：逐分区找 boot.scr，装到内存后
 * 把脚本里的 "mmc " 就地改成当前设备类型（3 字母，等长替换），再 source。
 */
/*
 * 以下四个加载地址必须落在 SoC 的 DRAM 窗口内。
 *   RK3568: DRAM 从 0x00000000 起，沿用原值。
 *   RK3576: DRAM 从 0x40000000 起（rk3576_common.h CFG_SYS_SDRAM_BASE），
 *           沿用 RK3568 的低地址会直接 Data abort（far=0x0a000000）。
 *   参考 rk3576_common.h 的默认 env：
 *     kernel_addr_r=0x40400000 fdt_addr_r=0x48300000 ramdisk_addr_r=0x4a200000
 *   scriptaddr 没有照抄默认 env 的 0x40500000：它会和 kernel_addr_r 的
 *   增长区间重叠，而 image_locate_script() 是原地解析脚本，kernel 加载
 *   时会把脚本本身覆盖掉。这里改用 0x4f000000（ramdisk 0x4a200000 与
 *   fdtoverlay 0x52100000 之间，远离 U-Boot 重定位区 ~0xffd3xxxx）。
 */
#if CONFIG_IS_ENABLED(ROCKCHIP_RK3576)
#define RKDEV_SCRIPT_ADDR	0x4f000000UL
#define RKDEV_KERNEL_ADDR	0x40400000UL
#define RKDEV_FDT_ADDR		0x48300000UL
#define RKDEV_RAMDISK_ADDR	0x4a200000UL
#else
#define RKDEV_SCRIPT_ADDR	0x0a000000UL
#define RKDEV_KERNEL_ADDR	0x02080000UL
#define RKDEV_FDT_ADDR		0x0a100000UL
#define RKDEV_RAMDISK_ADDR	0x0b000000UL
#endif
#define RKDEV_SCRIPT_MAX	0x40000

static const char *rkdev_devtype(struct blk_desc *desc)
{
	switch (desc->uclass_id) {
	case UCLASS_USB:
		return "usb";
	case UCLASS_MMC:
		return "mmc";
	case UCLASS_SCSI:
		return "scsi";
	case UCLASS_NVME:
		return "nvme";
	case UCLASS_AHCI:
		return "sata";
	default:
		return NULL;
	}
}

/*
 * 把 boot.scr 里的 "mmc " 换成当前设备类型（usb / nvme）。
 *
 * 不能直接用 strstr：脚本是 legacy image，头 64 字节里 ih_size 那半截就是
 * 0x00，紧随其后还有 8 字节长度前缀。从 buf 起扫，第一个 0 就把字符串截断，
 * 一处都改不到 —— 之前日志里脚本照样按 "mmc 0x0" 跑、报
 * "Bad device specification mmc 0x0" 就是这个原因。
 * 改成按字节比，忽略 0，长度用 filesize 卡住，头 64 字节不碰。
 *
 * "usb " 和 "mmc " 一样长，可以原地换；"nvme " 多一个字节，必须整体后移，
 * 再把 ih_size、正文前那 4 字节长度前缀、ih_dcrc / ih_hcrc 一起改对。
 * source 走 image_locate_script()，它会先比 len 和 remaining、再校验 dcrc，
 * 任何一项对不上就直接拒绝执行（"Bad data crc" / -EINVAL）。
 * 脚本 load 到 scriptaddr 0x0a000000，后面 1 MiB 才是 fdt，位置够用。
 */
static void rkdev_script_patch(const char *devtype, u32 len)
{
	struct legacy_img_hdr *hdr;
	u8 *buf;
	u32 i, n = 0, dsz, add;
	u64 blen;
	size_t dl = strlen(devtype);

	if (len <= sizeof(struct legacy_img_hdr) + 2 * sizeof(u32) || dl < 3)
		return;

	add = dl - 3;
	buf = map_sysmem(RKDEV_SCRIPT_ADDR, RKDEV_SCRIPT_MAX);

	for (i = 72; i + 4 <= len; i++) {
		if (memcmp(buf + i, "mmc ", 4))
			continue;
		if (len + add >= RKDEV_SCRIPT_MAX)
			break;
		memmove(buf + i + 4 + add, buf + i + 4, len - i - 4);
		memcpy(buf + i, devtype, dl);
		buf[i + dl] = ' ';
		len += add;
		i += dl;
		n++;
	}

	/*
	 * 正文一改，legacy 头的 ih_dcrc 就对不上了，source 会直接
	 * 报 "Bad data crc" 拒绝执行（boot/image-board.c:image_locate_script）。
	 * 这里按 image_check_dcrc / image_check_hcrc 的算法把两个 CRC 重算：
	 * dcrc 覆盖头后面 ih_size 字节，hcrc 覆盖 64 字节头本身（hcrc 字段按 0 算）。
	 */
	if (n) {
		hdr = (struct legacy_img_hdr *)buf;
		dsz = be32_to_cpu(hdr->ih_size);
		if (dsz && dsz + add * n <= RKDEV_SCRIPT_MAX - sizeof(*hdr)) {
			hdr->ih_size = cpu_to_be32(dsz + add * n);

			/* IH_TYPE_SCRIPT 正文前是 be32 长度，source 拿它卡脚本长度 */
			blen = ((u64)buf[sizeof(*hdr)] << 24) |
			       ((u64)buf[sizeof(*hdr) + 1] << 16) |
			       ((u64)buf[sizeof(*hdr) + 2] << 8) |
			       (u64)buf[sizeof(*hdr) + 3];
			blen += (u64)add * n;
			buf[sizeof(*hdr)] = blen >> 24;
			buf[sizeof(*hdr) + 1] = blen >> 16;
			buf[sizeof(*hdr) + 2] = blen >> 8;
			buf[sizeof(*hdr) + 3] = blen;

			hdr->ih_dcrc = cpu_to_be32(crc32(0, buf + sizeof(*hdr),
							 dsz + add * n));
			hdr->ih_hcrc = 0;
			hdr->ih_hcrc = cpu_to_be32(crc32(0, (u8 *)hdr,
							 sizeof(*hdr)));
		}
	}
	unmap_sysmem(buf);

	printf("rkweb: boot.scr 替换 mmc -> %s，共 %u 处，长度与 CRC 已重算\n",
	       devtype, n);
}

/* 内置 initramfs：board/rockchip/rkdev/initrd.S 里 .incbin 的 uImage */
extern const u8 rkweb_initrd_start[], rkweb_initrd_end[];

/*
 * 脚本正文里的字面量替换（可不等长），并把 legacy 头的 ih_size、正文前的
 * be32 长度、ih_dcrc、ih_hcrc 一起重算 —— 与 rkdev_script_patch() 同一套
 * 算法（source 走 boot/image-board.c:image_locate_script，四样缺一即拒跑）。
 * 只替换找到的第一处。
 */
static int rkdev_script_replace(u32 len, const char *needle, const char *repl)
{
	struct legacy_img_hdr *hdr;
	u8 *buf, *hit = NULL;
	u32 i, dsz, nl = strlen(needle), rl = strlen(repl);
	int add = (int)rl - (int)nl;
	u64 blen;

	if (!nl || !add)
		return -EINVAL;

	buf = map_sysmem(RKDEV_SCRIPT_ADDR, RKDEV_SCRIPT_MAX);

	for (i = 72; i + nl <= len; i++) {
		if (!memcmp(buf + i, needle, nl)) {
			hit = buf + i;
			break;
		}
	}
	if (!hit) {
		unmap_sysmem(buf);
		return -ENOENT;
	}
	if (add > 0 && len + add >= RKDEV_SCRIPT_MAX) {
		unmap_sysmem(buf);
		return -ENOSPC;
	}

	memmove(hit + rl, hit + nl, len - (u32)(hit - buf) - nl);
	memcpy(hit, repl, rl);

	hdr = (struct legacy_img_hdr *)buf;
	dsz = be32_to_cpu(hdr->ih_size);
	if (dsz && (int)dsz + add > 0 &&
	    dsz + add <= RKDEV_SCRIPT_MAX - sizeof(*hdr)) {
		hdr->ih_size = cpu_to_be32(dsz + add);

		blen = ((u64)buf[sizeof(*hdr)] << 24) |
		       ((u64)buf[sizeof(*hdr) + 1] << 16) |
		       ((u64)buf[sizeof(*hdr) + 2] << 8) |
		       (u64)buf[sizeof(*hdr) + 3];
		blen += add;
		buf[sizeof(*hdr)] = blen >> 24;
		buf[sizeof(*hdr) + 1] = blen >> 16;
		buf[sizeof(*hdr) + 2] = blen >> 8;
		buf[sizeof(*hdr) + 3] = blen;

		hdr->ih_dcrc = cpu_to_be32(crc32(0, buf + sizeof(*hdr),
						 dsz + add));
		hdr->ih_hcrc = 0;
		hdr->ih_hcrc = cpu_to_be32(crc32(0, (u8 *)hdr, sizeof(*hdr)));
	}
	unmap_sysmem(buf);

	return 0;
}

/*
 * fnOS 这类镜像把 rockchip,rk3568-pcie3-phy 编成了模块（CONFIG_PHY_ROCKCHIP_
 * SNPS_PCIE3=m），而 rootfs 就在 NVMe 上：没有这个模块，pcie3x1/pcie3x2 永远
 * deferred probe（"missing PHY"），NVMe 不出现，rootwait 无限等，串口上表现
 * 就是 Starting kernel 之后彻底静默。
 *
 * 破解办法是在内核挂 root 之前把模块顶进去，所以 U-Boot 自带一份 initramfs
 * （静态 /init + phy-rockchip-snps-pcie3.ko，包成 ramdisk uImage —— booti 的
 * initrd 要带 legacy 头才拿得到长度，裸 cpio.gz 需要 addr:size）。
 *
 * 盘上放 initrd.uimg 时优先用盘上的：fnOS 升内核后模块 vermagic 会变，
 * 那时只需替换 p1 上这个文件，不必重刷 U-Boot。
 */
static void rkdev_initrd_stage(struct blk_desc *desc, const char *devtype,
			       int part, u32 script_len)
{
	size_t sz = (size_t)(rkweb_initrd_end - rkweb_initrd_start);
	char cmd[96];
	char repl[40];
	void *dst;

	snprintf(cmd, sizeof(cmd), "load %s %d:%d 0x%lx initrd.uimg",
		 devtype, desc->devnum, part, RKDEV_RAMDISK_ADDR);
	if (!run_command(cmd, 0) && env_get_hex("filesize", 0) > 0) {
		printf("rkweb: initramfs 用盘上的 initrd.uimg（%lu B）\n",
		       env_get_hex("filesize", 0));
	} else if (desc->uclass_id == UCLASS_NVME) {
		/*
		 * 内置 initramfs 只给 NVMe 启动用：它的 /init 里写死了等
		 * /dev/nvme0n1p2（G68-Plus 的 fnOS 装在 NVMe 上），并加载
		 * rockchip pcie3 phy 模块。UFS/SATA/eMMC/USB 的 root 不依赖
		 * pcie3 phy，顶进去反而被这份 /init 接管：UFS 上永远等不到
		 * nvme0n1p2（日志 "fnos-initrd: /dev/nvme0n1p2 never appeared"）。
		 * 这类盘保持脚本里的 initrd_load_addr="-"（booti 的 "-" = 无 initrd），
		 * 让内核直接按 root=PARTUUID 挂根。
		 */
		dst = map_sysmem(RKDEV_RAMDISK_ADDR, sz);
		memcpy(dst, rkweb_initrd_start, sz);
		unmap_sysmem(dst);
		printf("rkweb: initramfs 用内置的（%u B）-> 0x%lx\n",
		       (u32)sz, RKDEV_RAMDISK_ADDR);
	} else {
		printf("rkweb: %s 启动，盘上没有 initrd.uimg，保持脚本 initrd_load_addr=\"-\"（不注入内置 fnOS initrd）\n",
		       devtype);
		return;
	}

	snprintf(repl, sizeof(repl), "initrd_load_addr=0x%lx",
		 RKDEV_RAMDISK_ADDR);
	if (!rkdev_script_replace(script_len, "initrd_load_addr=\"-\"", repl))
		printf("rkweb: boot.scr 的 initrd 已指向 0x%lx\n",
		       RKDEV_RAMDISK_ADDR);
}

static int rkdev_boot_script(struct blk_desc *desc, const char *id)
{
	const char *devtype = rkdev_devtype(desc);
	struct disk_partition info;
	char cmd[128];
	u32 slen;
	int part;

	if (!devtype)
		return -ENODEV;

	/*
	 * 刚写完盘的设备，blk 的 part_type 还是"上一次扫描时"的样子：
	 * 开机时盘上还是旧 GPT 就被判成 PART_TYPE_EFI，之后把镜像（MBR）写进去
	 * 再按 EFI 解析当然一个分区都没有。强制重探一次。
	 */
	part_init(desc);

	/* 厂商脚本里用到的地址变量，板级 env 不一定定义 */
	env_set_hex("kernel_addr_r", RKDEV_KERNEL_ADDR);
	env_set_hex("fdt_addr_r", RKDEV_FDT_ADDR);
	env_set_hex("ramdisk_addr_r", RKDEV_RAMDISK_ADDR);
	env_set_hex("scriptaddr", RKDEV_SCRIPT_ADDR);
	env_set("devtype", devtype);
	env_set_hex("devnum", desc->devnum);
	/* initramfs 由 rkdev_initrd_stage() 自己落盘，见那里的注释 */

	for (part = 1; part <= 16; part++) {
		static const char *const names[] = {
			"boot.scr", "/boot/boot.scr",
		};
		int i;

		if (part_get_info(desc, part, &info))
			continue;

		printf("rkweb: %s 分区 %d 起 LBA %llu，%llu 扇区\n", id, part,
		       (unsigned long long)info.start,
		       (unsigned long long)info.size);
		env_set_hex("distro_bootpart", part);

		for (i = 0; i < ARRAY_SIZE(names); i++) {
			snprintf(cmd, sizeof(cmd), "load %s %d:%d 0x%lx %s",
				 devtype, desc->devnum, part, RKDEV_SCRIPT_ADDR,
				 names[i]);
			if (!run_command(cmd, 0) && env_get_hex("filesize", 0))
				break;
		}
		if (i == ARRAY_SIZE(names)) {
			printf("rkweb: %s 分区 %d 没有 boot.scr\n", id, part);
			continue;
		}

		printf("rkweb: %s 分区 %d 找到 boot.scr，按厂商脚本启动\n",
		       id, part);

		/*
		 * 脚本里写死 mmc ${devnum}，非 mmc 设备把命令前缀换掉。
		 * "nvme " 比 "mmc " 长一个字节，按字节挪位并重算长度/CRC。
		 */
		/* stage initrd 会覆盖 filesize，先把脚本正文长度存下来 */
		slen = env_get_hex("filesize", RKDEV_SCRIPT_MAX);

		if (strcmp(devtype, "mmc"))
			rkdev_script_patch(devtype, slen);

		rkdev_initrd_stage(desc, devtype, part, slen);

		snprintf(cmd, sizeof(cmd), "source 0x%lx", RKDEV_SCRIPT_ADDR);
		run_command(cmd, 0);

		printf("rkweb: %s 分区的 boot.scr 已返回\n", id);
		return 0;
	}

	return -ENOENT;
}

/*
 * 从一个块设备启动：安卓盘走 rkandroid（含 BCB 与 TEE/AVB 处理），
 * 其它盘先让镜像自带的 boot.scr / extlinux 跑，eMMC 上再兜底内置加载器。
 */
static void rkdev_boot_dev(struct blk_desc *desc, const char *id)
{
	bool mmc0 = (desc->uclass_id == UCLASS_MMC && desc->devnum == 0);
	char cmd[48];

	/*
	 * 默认交棒策略：显示保持点亮，交给内核自己认领。
	 *
	 * board_fdt_fixup() -> rockchip_display_fixup() 会把 logo,offset /
	 * logo,width / logo,height / video,* 写进内核 DTB，并把 U-Boot 的
	 * framebuffer 登记成 drm-logo 预留区；内核 rockchip_drm_logo 认领后
	 * 用 vop2 loader_protect 保住当前时序，不做二次 modeset。
	 *
	 * 想退回"交棒前把 VOP2 / HDMI PHY 全关掉"的老做法：rkweb_display_handoff=0
	 */
	if (rkweb_display_handoff_off())
		rkweb_fb_off();

	if (mmc0 && rkand_disk_is_android()) {
		rkdev_bcb_write(RKDEV_BCB_CMD_NORMAL);
		printf("rkweb: booting Android from %s\n", id);
		run_command("rkandroid autoboot", 0);
		printf("rkweb: Android boot on %s returned\n", id);
		rkweb_fb_init();
		rkweb_fb_show("BOOT FAILED", "Android did not start", id, "");
		return;
	}

	/*
	 * U 盘 / NVMe 上的 iStoreOS 整盘镜像只有 p1 里的 boot.scr，脚本正文写死
	 * "mmc ${devnum}"。bootstd 的 script 方法会原样跑它、不做设备名替换
	 * （日志里 "** Booting bootflow ... with script" 后面那串
	 *  "Bad device specification mmc 0x0" 就是它），所以这种盘先走我们这条
	 * 能打补丁的路，失败了再让 bootflow 去找 extlinux。
	 */
	if (desc->uclass_id != UCLASS_MMC && !rkdev_boot_script(desc, id))
		printf("rkweb: %s 的厂商 boot.scr 执行完返回了\n", id);

	printf("rkweb: scanning %s for Linux boot files\n", id);
	{
		char bdev[RKWEB_ID_LEN];

		/*
		 * bootstd 只认块设备接口名（scsi0 / mmc0 …），UFS 的逻辑盘在
		 * bootdev 里是 scsiN；页面上的 id 是 ufs0，递进去之前换算回去。
		 */
		if (desc->uclass_id == UCLASS_SCSI)
			snprintf(bdev, sizeof(bdev), "scsi%d", desc->devnum);
		else
			snprintf(bdev, sizeof(bdev), "%s", id);
		snprintf(cmd, sizeof(cmd), "bootflow scan -bG %s", bdev);
	}
	run_command(cmd, 0);
	printf("rkweb: %s bootflow returned\n", id);

	/* eMMC 上先让 bootflow 试内置镜像，再兜底厂商 boot.scr */
	if (desc->uclass_id == UCLASS_MMC && !rkdev_boot_script(desc, id))
		puts("rkweb: 厂商 boot.scr 执行完返回了，继续兜底\n");

	if (mmc0) {
		puts("rkweb: bootflow 没起来，改用内置加载器\n");
		if (!rkand_boot_linux()) {
			puts("rkweb: 内核已接管（不应返回）\n");
			for (;;)
				mdelay(1000);
		}
		puts("rkweb: 内置加载器也没起来\n");
	}

	/* 走到这里说明没起来，把大屏重新点起来好让人看见 */
	rkweb_fb_init();
	rkweb_fb_show("BOOT FAILED", "nothing bootable", id, "");
}

/* 按类枚举 blk 设备；want 非空时只试那一个 devnum 对应的 id */
static void rkdev_boot_class(const struct rkdev_cls *c, const char *want)
{
	struct udevice *dev;

	if (c->probe)
		run_command(c->probe, 0);

	uclass_first_device(UCLASS_BLK, &dev);
	while (dev) {
		struct blk_desc *desc = dev_get_uclass_plat(dev);

		if (desc && desc->uclass_id == c->cls && desc->lba &&
		    !desc->hwpart &&
		    (c->cls != UCLASS_SCSI ||
		     rkdev_blk_is_ufs(dev) == !strcmp(c->name, "ufs")) &&
		    /* UFS 只有 LUN0 是用户数据区，LUN1.. 是 well-known LUN */
		    !(c->cls == UCLASS_SCSI && rkdev_blk_is_ufs(dev) &&
		      desc->lun != 0)) {
			char id[RKWEB_ID_LEN];

			snprintf(id, sizeof(id), "%s%d", c->name, desc->devnum);
			if (!want || !strcmp(id, want))
				rkdev_boot_dev(desc, id);
		}
		uclass_next_device(&dev);
	}
}

static void rkdev_boot_flow(void)
{
	const char *env = env_get("rkweb_order");
	char list[64], *tok, *p;

	snprintf(list, sizeof(list), "%s",
		 (env && *env) ? env : "mmc,usb,nvme,scsi,ufs");
	printf("rkweb: boot order %s\n", list);

	for (tok = list; tok && *tok; tok = p) {
		const struct rkdev_cls *c;

		p = strchr(tok, ',');
		if (p)
			*p++ = 0;
		else
			p = tok + strlen(tok);

		c = rkdev_cls_find(tok);
		if (!c) {
			printf("rkweb: 启动顺序里的 \"%s\" 不认识，跳过\n", tok);
			continue;
		}
		rkdev_boot_class(c, strlen(tok) > strlen(c->name) ? tok : NULL);
	}

	/* 这一轮已经把 usb / nvme / scsi 点过一遍，网页侧不必再来一次 */
	rkweb_note_scan();
}

#ifdef CONFIG_BUTTON
/*
 * 等一次按键事件：0 = 短按（按下后松开），1 = 长按到确认阈值。
 * 用的是板上 loader 键，adc-keys 里按键码被改成 KEY_POWER 的那颗。
 */
static int rkdev_menu_wait_key(void)
{
	ulong start = 0;
	int down = 0;
#ifdef CONFIG_USB_KEYBOARD
	static struct stdio_dev *kbd;
#endif

	for (;;) {
#ifdef CONFIG_USB_KEYBOARD
		if (!kbd)
			kbd = stdio_get_by_name("usbkbd");
		if (kbd && kbd->tstc(kbd)) {
			int k = kbd->getc(kbd);

			/* 回车当确认，其它任何键当"下一个" */
			return (k == '\r' || k == '\n') ? 1 : 0;
		}
#endif
		if (button_is_on(KEY_POWER)) {
			if (!down) {
				down = 1;
				start = get_timer(0);
			} else if (get_timer(0) - start >= RKDEV_MENU_CONFIRM_MS) {
				/* 松手再返回，免得一键连发 */
				while (button_is_on(KEY_POWER))
					udelay(20000);
				return 1;
			}
		} else if (down) {
			return 0;
		}
		udelay(20000);
	}
}

/*
 * 启动项菜单：短按换下一项，长按确认。
 *
 * 选 Web flasher 直接返回 RKDEV_KEY_WEB；其余项和正常启动流程走同一条
 * rkdev_boot_class()，安卓盘照样过 BCB 和 TEE/AVB 处理。起不来才回到
 * 菜单，屏幕上会先闪一下 BOOT FAILED。
 */
static int rkdev_boot_menu(void)
{
	static const char *const items[] = {
		"TF card",
		"eMMC",
		"USB",
		"NVMe",
		"UFS",
		"SATA",
		"Web flasher",
	};
	static const char *const ids[] = {
		"mmc1", "mmc0", "usb", "nvme", "ufs", "scsi", NULL,
	};
	const int n = ARRAY_SIZE(items);
	int sel = 0;

	printf("rkweb: boot menu up, tap = next, hold %d ms = boot\n",
	       RKDEV_MENU_CONFIRM_MS);

	rkweb_fb_init();

	/* 进来时 loader 键还按着，先等它松开，否则第一轮就被当成确认 */
	while (button_is_on(KEY_POWER))
		udelay(20000);

	for (;;) {
		rkweb_fb_menu("BOOT MENU", items, n, sel,
			      "tap: next   hold 1s: boot");

		if (!rkdev_menu_wait_key()) {
			sel = (sel + 1) % n;
			printf("rkweb: boot menu -> %s\n", items[sel]);
			continue;
		}

		printf("rkweb: boot menu select %s\n", items[sel]);
		if (!ids[sel])
			return RKDEV_KEY_WEB;

		rkweb_fb_show("BOOTING", items[sel], "", "");
		{
			const struct rkdev_cls *c = rkdev_cls_find(ids[sel]);
			const char *want = ids[sel];

			if (c) {
				if (strlen(want) <= strlen(c->name))
					want = NULL;
				rkdev_boot_class(c, want);
			}
		}

		/* 走回来就是没起来 */
		rkweb_fb_show("BOOT FAILED", items[sel], "", "");
		mdelay(1500);
	}
}
#endif /* CONFIG_BUTTON */

/* 网页「直接启动」：只试指定的这一个目标，失败就退回刷机界面 */
void rkdev_boot_target(const char *id)
{
	const struct rkdev_cls *c = rkdev_cls_find(id);
	struct blk_desc *desc;
	int idx;

	if (!c) {
		printf("rkweb: boot target %s: 不认识的接口\n", id);
		return;
	}
	idx = rkweb_target_index(id);
	desc = rkweb_target_desc(idx);
	if (!desc) {
		printf("rkweb: boot target %s: 设备不在列表里\n", id);
		return;
	}
	printf("rkweb: boot %s on request\n", id);
	rkdev_boot_dev(desc, id);
}

/*
 * 网络魔术包指定启动项：和启动菜单选中后走同一条 rkdev_boot_class()，
 * 安卓盘照样过 BCB/TEE/AVB。成功不返回，失败才落回默认启动顺序。
 * id: mmc1=TF 卡, mmc0=eMMC, usb/nvme/scsi=对应接口。
 */
static void rkdev_boot_id(const char *id)
{
	const struct rkdev_cls *c = rkdev_cls_find(id);
	const char *want = id;

	if (!c) {
		printf("rkweb: magic boot: unknown target '%s'\n", id);
		return;
	}
	if (strlen(want) <= strlen(c->name))
		want = NULL;
	rkdev_boot_class(c, want);
}

static const char *rkdev_boot_label(const char *id)
{
	if (!strcmp(id, "mmc1"))
		return "TF card";
	if (!strcmp(id, "mmc0"))
		return "eMMC";
	if (!strcmp(id, "usb"))
		return "USB";
	if (!strcmp(id, "nvme"))
		return "NVMe";
	if (!strncmp(id, "ufs", 3))
		return "UFS";
	if (!strcmp(id, "scsi"))
		return "SATA";
	return id;
}

/* 设置页：开机直接进网页刷机 */
static bool rkdev_auto_web(void)
{
	const char *v = env_get("rkweb_auto");

	/*
	 * 只有显式 rkweb_auto=1 才直接进网页刷机；
	 * env 掉失 / 全新板默认走启动流程，系统起不来会 fallback 回刷机页。
	 */
	return v && *v == '1';
}

/*
 * 开机网络魔术包：默认开启，rkweb_netboot=0 关闭。
 * 监听时长由 rkweb_netwait 控制（毫秒，默认 8000，夹在 1~30s）。
 */
static bool rkdev_netboot_on(void)
{
	const char *v = env_get("rkweb_netboot");

	return !v || *v != '0';
}

static ulong rkdev_netwait_ms(void)
{
	const char *v = env_get("rkweb_netwait");
	ulong ms = 8000;

	if (v && *v)
		ms = simple_strtoul(v, NULL, 10);
	if (ms < 1000)
		ms = 1000;
	if (ms > 30000)
		ms = 30000;
	return ms;
}

static int do_rkdevboot(struct cmd_tbl *cmdtp, int flag, int argc,
			char *const argv[])
{
	int key;
	char bcb[40];

	/*
	 * 系统里执行 reboot loader 会往 misc 的 BCB 写 "bootloader"。
	 * 开关打开就把这单接过来，清掉 BCB 再进网页刷机，免得系统那边
	 * 下一轮又看到这条命令；开关关着就原样交给系统自己的逻辑。
	 */
	if (env_get("rkweb_force_web")) {
		printf("rkweb: boot mode register said loader, going to web flasher\n");
		env_set("rkweb_force_web", NULL);
		key = RKDEV_KEY_WEB;
	} else if (rkdev_reboot_loader_on() &&
	    rkdev_bcb_read(bcb, sizeof(bcb)) == 0 &&
	    (!strcmp(bcb, RKDEV_BCB_CMD_LOADER) ||
	     !strcmp(bcb, RKDEV_BCB_CMD_LOADER_ALT))) {
		printf("rkweb: BCB '%s' -> web flasher\n", bcb);
		rkdev_bcb_write(RKDEV_BCB_CMD_NORMAL);
		key = RKDEV_KEY_WEB;
	} else if (rkdev_auto_web()) {
		printf("rkweb: rkweb_auto=1，开机直接进网页刷机\n");
		key = RKDEV_KEY_WEB;
	} else {
		key = rkdev_poll_key();
	}

if (key == RKDEV_KEY_SHELL)
		return 0;	/* 回到 U-Boot 命令行 */

	/*
	 * 按键窗口没触发时，再加载网口听一会儿网络魔术广播：
	 * Windows 端发 UDP 广播 RKWEB1 到 7777，收到就进网页刷机。
	 * 没收到就照常走启动顺序，不影响正常开机。
	 */
	if (key != RKDEV_KEY_WEB && rkdev_netboot_on()) {
		ulong wait = rkdev_netwait_ms();
		const char *mcmd;

		printf("rkweb: network magic listen %lu ms (UDP 7777)\n", wait);
		rkweb_fb_init();
		rkweb_fb_show("NETWORK BOOT",
			      "Waiting for magic broadcast ...",
			      "Send RKWEB2:<cmd> to UDP 7777",
			      "Boot normally after timeout");
		if (rkweb_magic_listen(wait)) {
			mcmd = rkweb_magic_command();
			if (mcmd && !strcmp(mcmd, "web")) {
				key = RKDEV_KEY_WEB;
				rkweb_fb_show("MAGIC PACKET",
					      "Entering web flasher ...",
					      "", "");
			} else if (mcmd) {
				printf("rkweb: magic boot -> %s\n", mcmd);
				rkweb_fb_show("MAGIC BOOT",
					      rkdev_boot_label(mcmd),
					      "Booting from selected device ...",
					      "");
				rkdev_boot_id(mcmd);
				/* 没起来才会走到这：提示后落回默认启动顺序 */
				rkweb_fb_show("BOOT FAILED",
					      rkdev_boot_label(mcmd),
					      "Fallback to boot order ...",
					      "");
				mdelay(1500);
			} else {
				key = RKDEV_KEY_WEB;
			}
		} else {
			rkweb_fb_show("BOOTING",
				      "No magic packet, continue boot ...",
				      "", "");
		}
	}

	if (key == RKDEV_KEY_WEB) {
		printf("rkweb: entering web flasher\n");
		run_command("rkweb", 0);
		printf("rkweb: leaving web flasher\n");
	}

	/* 按 env rkweb_order 的顺序逐个试，成功就交棒，不返回 */
	rkdev_boot_flow();
	puts("rkweb: no bootable system on any device in the boot order\n");

	if (!rkweb_boot_fallback())
		return CMD_RET_FAILURE;

	/*
	 * Android 和 Linux 都没起来：回到 web 刷机服务，直到用户断电或刷完重启。
	 * rkweb 命令退出后再进一次，避免直接掉到命令行提示符。
	 */
	for (;;) {
		printf("rkweb: all boot paths failed, entering web flasher\n");
		run_command("rkweb", 0);
		printf("rkweb: web flasher exited, restarting it\n");
		mdelay(500);
	}
}

U_BOOT_CMD(rkdevboot, 1, 0, do_rkdevboot,
	   "boot eMMC Android (rkandroid) or Linux, any key for web flasher",
	   "\n"
	   "    waits 3s: any key, or holding the power key 2s, enters 'rkweb';\n"
   "    Ctrl+C in that window drops to the U-Boot prompt\n"
	   "    otherwise boots eMMC using Android partitions or Linux boot files\n");

/* ------------------------------------------------------------------ */
/* RK3568 USB 门控                                                      */
/* ------------------------------------------------------------------ */
/*
 * 这棵树的 clk_rk3568.c 没有 .enable，clk_enable() 是空操作，dwc3/ehci 的
 * 时钟门从来没被打开过：dwc3_core_init() 读 GSNPSID 得到 0，判成"不是
 * DesignWare USB3 核"直接返回 -ENODEV，外层就打印 "Port not available."。
 * 这里按 Linux 的 gate 编号直接把 PD_PIPE / PD_USB 下的门全放开。
 */
#if CONFIG_IS_ENABLED(ROCKCHIP_RK3568)
#define G68_CRU_BASE		0xfdd20000UL
#define G68_CLKGATE(n)		(G68_CRU_BASE + 0x300 + 4 * (n))
#define G68_USB3_BASE		0xfcc00000UL
#define G68_DWC3_GSNPSID	0xc120

static void g68_gate_open(u32 reg, u32 mask)
{
	u32 v = readl((void *)(ulong)reg);

	/* Rockchip 门控寄存器高 16 位是写使能：写 1 才生效 */
	writel((v & ~mask) | (mask << 16), (void *)(ulong)reg);
}

/*
 * 这些地址是 RK3568 的 CRU / USB3OTG 寄存器，换 SoC 写过去就是踩别的外设
 * （RK3576 上 0xfdd20000 根本不在 CRU 的地址段），所以只在 RK3568 上做。
 */
static void g68_usb_clk_force(void)
{
	u32 g10 = G68_CLKGATE(10), g16 = G68_CLKGATE(16);
	/*
	 * CON(10): bit0 aclk_pipe, bit1 pclk_pipe, bit8 aclk_usb3otg0,
	 *          bit9 clk_usb3otg0_ref, bit10 clk_usb3otg0_suspend,
	 *          bit12/13/14 = usb3otg1 的 aclk/ref/suspend
	 */
	u32 m10 = 0x00007703;
	/*
	 * CON(16): bit0 aclk_usb, bit1 hclk_usb, bit2 pclk_usb,
	 *          bit12/13 hclk_usb2host0(_arb), bit14/15 hclk_usb2host1(_arb)
	 */
	u32 m16 = 0x0000f007;

	printf("rkweb: usb clk cfg10=0x%08x cfg16=0x%08x snpsid=0x%08x\n",
	       readl((void *)(ulong)g10), readl((void *)(ulong)g16),
	       readl((void *)(ulong)(G68_USB3_BASE + G68_DWC3_GSNPSID)));

	g68_gate_open(g10, m10);
	g68_gate_open(g16, m16);

	printf("rkweb: usb clk cfg10=0x%08x cfg16=0x%08x snpsid=0x%08x\n",
	       readl((void *)(ulong)g10), readl((void *)(ulong)g16),
	       readl((void *)(ulong)(G68_USB3_BASE + G68_DWC3_GSNPSID)));
}

/*
 * 冷启动时 NVMe 能正常初始化；但热重启后 PCIe 3.3V 一直没有断过，
 * 某些 DRAM-less 盘的固件会卡在拒绝所有 admin 命令的状态
 * （Set Features / Create CQ / Create SQ 全返回 Invalid Opcode）。
 * 在 PCIe 控制器探测前把 vcc3v3_pcie（GPIO0_PD4）断 300ms 再上电，
 * 给 NVMe 做一次真正的掉电复位；必须在任何 PCIe probe 之前执行。
 */
static void g68_pcie_power_cycle(void)
{
	ofnode node = ofnode_path("/vcc3v3-pcie");
	struct dm_regulator_uclass_plat *uc;
	struct udevice *reg;
	bool saved_always;
	int ret, was_on;

	if (!ofnode_valid(node))
		return;

	ret = uclass_get_device_by_ofnode(UCLASS_REGULATOR, node, &reg);
	if (ret) {
		printf("rkweb: vcc3v3-pcie regulator not found (%d), skip power cycle\n",
		       ret);
		return;
	}

	uc = dev_get_uclass_plat(reg);
	was_on = regulator_get_enable(reg);
	saved_always = uc->always_on;

	/* regulator_set_enable(false) 会拒绝 always-on，暂存后恢复 */
	uc->always_on = false;
	ret = regulator_set_enable(reg, false);
	if (ret) {
		uc->always_on = saved_always;
		printf("rkweb: vcc3v3-pcie power off failed (%d)\n", ret);
		return;
	}

	mdelay(300);
	ret = regulator_set_enable(reg, true);
	uc->always_on = saved_always;
	if (ret) {
		printf("rkweb: vcc3v3-pcie power on failed (%d)\n", ret);
		return;
	}

	mdelay(100);
	printf("rkweb: vcc3v3-pcie power cycled (was_on=%d)\n", was_on);
}
#else
/* 非 RK3568：Clk 驱动自己管门控，这里什么都不用做 */
static void g68_usb_clk_force(void)
{
}

static void g68_pcie_power_cycle(void)
{
}
#endif

/* ------------------------------------------------------------------ */
/* USB VBUS (5V rails switched by GPIO1_A4 / GPIO1_A1)                */
/* ------------------------------------------------------------------ */
/*
 * The three USB rails are bound as regulator-fixed in the DTS, but U-Boot
 * may fail to bind them ("regulator-name has nonunique value"), and the
 * inno-usb2 phy then gets no vbus supply, so the ports stay unpowered and
 * no USB stick is ever enumerated. Drive them here explicitly; this runs
 * after all DM scanning, so both the regulator and the raw GPIO path work.
 */
static void rkweb_usb_vbus_on(const char *path)
{
	struct udevice *dev;
	struct gpio_desc gpio;
	ofnode node;
	int ret;

	node = ofnode_path(path);
	if (!ofnode_valid(node))
		return;		/* 别的板子没有这一路，静默跳过 */

	if (!uclass_get_device_by_ofnode(UCLASS_REGULATOR, node, &dev)) {
		ret = regulator_set_enable(dev, true);
		if (ret)
			printf("rkweb: usb vbus %s: regulator enable ret %d\n",
			       path, ret);
	}

	/*
	 * 不管 regulator 那一步结果如何，都把 GPIO 直接再拉一遍：
	 * regulator-fixed 认为 always-on 已经使能时不会重写引脚，
	 * 而引脚如果没被 mux 成 GPIO，量出来就是没有 5V。
	 */

	ret = gpio_request_by_name_nodev(node, "gpio", 0, &gpio,
					 GPIOD_IS_OUT | GPIOD_IS_OUT_ACTIVE);
	if (ret) {
		/* -EBUSY：regulator-fixed 已经占用了这个 GPIO 并使能，属正常 */
		if (ret != -EBUSY)
			printf("rkweb: usb vbus %s: gpio request ret %d\n",
			       path, ret);
		return;
	}

	dm_gpio_set_value(&gpio, 1);
	debug("rkweb: usb vbus %s: gpio%d -> %d\n", path,
	      gpio.offset, dm_gpio_get_value(&gpio));
}

static const char *const rkweb_vbus_paths[] = {
	"/vcc5v0-usb30",	/* DC-A588: USB3 OTG 口 */
	"/vcc5v0-usb30-host",	/* DC-A588: USB3 host 口 */
	"/vcc5v0-host",		/* Toybrick X10: 所有 USB host 口 */
	"/vcc5v0-otg",		/* NSY-G68-Plus: USB3 OTG 口 5V（GPIO0_A5） */
	"/vbus5v0-typec",	/* Toybrick X10: Type-C 口 */
};

void rkweb_usb_vbus_refresh(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rkweb_vbus_paths); i++)
		rkweb_usb_vbus_on(rkweb_vbus_paths[i]);
}

/*
 * CONFIG_USB_KEYBOARD 会把默认 preboot 定成 "usb start"（boot/Kconfig 里
 * default "usb start" if USB_KEYBOARD），于是 autoboot 之前就会先枚举一遍
 * USB —— 这一遍和 rkweb 的「开机需要外接键盘」无关，开关设在
 * rkweb_usbkb 上管不到它，表现就是关掉选项后进 rkweb 前还在扫 usb。
 * 这里按设置把 preboot 对齐：关键盘就不预扫，开键盘才保留。
 */
static void rkweb_preboot_tune(void)
{
	const char *uk = env_get("rkweb_usbkb");
	const char *pb = env_get("preboot");
	bool off = (uk && *uk == '0');

	if (!pb)
		pb = "";

	if (off && !strcmp(pb, "usb start")) {
		env_set("preboot", "");
		printf("rkweb: usbkb=0，preboot 去掉 usb start，进 rkweb 前不枚举 USB\n");
	} else if (!off && !*pb) {
		env_set("preboot", "usb start");
		printf("rkweb: usbkb=1，preboot 补回 usb start\n");
	}
}

/*
 * fnOS / Armbian 这类 Distro 的 boot.cmd 靠 $soc 选串口：
 *     elif test $soc = 'rk3568'; then serial_addr=',0xfe660000'; serial_port='ttyS2'
 *     if test "${console}" = "serial" ...; then setenv consoleargs "console=${serial_port},1500000 ..."
 * $soc 为空或者不是恰好 "rk3568"（比如存成 rk3568b2）时，serial_port 就一直是空的，
 * 拼出来是 "console=,1500000 console=tty1"：内核解析不出端口名，只剩 console=tty1，
 * 串口一个字节都收不到。表现就是 "Starting kernel ..." 之后彻底静默，看着像卡内核。
 *
 * 不去猜 $soc 到底存了什么，直接把脚本要用的三个变量写好：
 *   serial_port / serial_addr —— 脚本只在 test $soc 命中时才 setenv，命中不了就用我们这份
 *   extraboardargs           —— 脚本把它追加在 bootargs 末尾，塞一个 earlycon，
 *                               这样哪怕 console= 还是坏的，内核最早那几十行也能出来
 */
static void rkweb_env_distro(void)
{
	const char *soc = env_get("soc");

	#if CONFIG_IS_ENABLED(ROCKCHIP_RK3576)
	env_set("soc", "rk3576");
	env_set("serial_addr", ",0x2ad40000");
	env_set("serial_port", "ttyS0");
	env_set("extraboardargs",
		"earlycon=uart8250,mmio32,0x2ad40000 ignore_loglevel loglevel=7");
	printf("rkweb: distro env -> soc=rk3576 (原值 %s) serial=%s earlycon+loglevel=7 on\n",
	       (soc && *soc) ? soc : "(空)", env_get("serial_port"));
#else
	env_set("soc", "rk3568");
	env_set("serial_addr", ",0xfe660000");
	env_set("serial_port", "ttyS2");
	/*
	 * 厂家 boot.cmd 用 loglevel=${verbosity} 拼命令行，而 fnEnv.txt 里
	 * verbosity=1 —— 门限压到 1，只有 panic 级才打得出来，
	 * "Starting kernel ..." 之后看起来就是死机。extraboardargs 追加在
	 * bootargs 最末尾，后出现的 loglevel 覆盖前面的，所以在这里硬顶。
	 */
	env_set("extraboardargs",
		"earlycon=uart8250,mmio32,0xfe660000 ignore_loglevel loglevel=7");

	printf("rkweb: distro env -> soc=rk3568 (原值 %s) serial=%s earlycon+loglevel=7 on\n",
	       (soc && *soc) ? soc : "(空)", env_get("serial_port"));
#endif
}


/*
 * RK3568 上三条 PCIe root port 在 6.x 内核里会被反复 runtime-suspend：
 * combphy 的 runtime PM 引用计数对不上（phy-fe840000 / phy-fe8c0000 一直刷
 * "Runtime PM usage count underflow"），每次 suspend 都把链路拆掉再重训，
 * 于是 pcieport 不停 "Recovering Root Port due to Link Down"，
 * 最后跑在 fe280000 上的 NVMe 掉控制器（CSTS=0xffffffff）→ 根分区读不到。
 * 内核自己给的三条规避参数就在这里补进 cmdline。
 * 想改/关：setenv rkweb_cmdline "xxx"（写 off 表示不追加）。
 */
#if CONFIG_IS_ENABLED(ROCKCHIP_RK3576)
/*
 * RK3576 没有上面那条 runtime PM / root port 复位的回归（6.18.x 上 PCIe
 * 链路稳定），默认不往内核命令行里塞参数；需要时再用 rkweb_cmdline 指定。
 */
#define RKWEB_CMDLINE_DEFAULT	""
#else
#define RKWEB_CMDLINE_DEFAULT \
	"pcie_aspm=off pcie_port_pm=off nvme_core.default_ps_max_latency_us=0"
#endif

void rkweb_cmdline_extend(void)
{
	const char *extra = env_get("rkweb_cmdline");
	const char *cur;
	char buf[768];

	if (!extra || !*extra)
		extra = RKWEB_CMDLINE_DEFAULT;
	if (!extra || !*extra || !strcmp(extra, "off") || !strcmp(extra, "-"))
		return;

	cur = env_get("bootargs");
	if (cur && strstr(cur, extra))
		return;

	if (snprintf(buf, sizeof(buf), "%s%s%s",
		     (cur && *cur) ? cur : "",
		     (cur && *cur) ? " " : "",
		     extra) >= (int)sizeof(buf)) {
		printf("rkweb: bootargs 过长，放弃追加 %s\n", extra);
		return;
	}

	env_set("bootargs", buf);
	printf("rkweb: bootargs += %s\n", extra);
}

int rk_board_late_init(void)
{
	rkweb_env_distro();
	g68_usb_clk_force();
	g68_pcie_power_cycle();
	rkweb_usb_vbus_refresh();
	rkweb_preboot_tune();
	return 0;
}
