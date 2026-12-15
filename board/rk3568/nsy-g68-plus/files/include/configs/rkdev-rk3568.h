/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * NSY-G68-Plus (RK3568) - U-Boot web flasher board
 *
 * 和 rkdev.h（RK3588 / DC-A588）的差别只有 include 的 SoC 公共头：
 * rkdev.h 写死了 rk3588_common.h，rk3568 的内存布局、IRAM 基址和
 * ENV_MEM_LAYOUT_SETTINGS 都在 rk3568_common.h 里。
 *
 * board/rockchip/rkdev/Kconfig 里按 ROCKCHIP_RK3568 选这份头，
 * SYS_BOARD / SYS_VENDOR 仍是 rkdev / rockchip，板级代码共用。
 */

#ifndef __RKDEV_RK3568_H
#define __RKDEV_RK3568_H

#include <configs/rk3568_common.h>

/* rockchip-common.h overrides CONFIG_BOOTCOMMAND, take it back */
#undef CONFIG_BOOTCOMMAND
#define CONFIG_BOOTCOMMAND	"rkdevboot"

/*
 * rockusb 下载模式的 idProduct。
 *
 * rk3588_common.h 里是写死的 0x350b，rk3568_common.h 没有这一条，而
 * drivers/usb/gadget/f_rockusb.c 直接把它当常量用，缺了会编译失败。
 * RK3568 的值由 Kconfig 的 USB_GADGET_PRODUCT_NUM 给出（0x350a，等于
 * maskrom 里的 rockusb 设备号），这里引用它而不是再抄一遍数字。
 */
#define CONFIG_ROCKUSB_G_DNL_PID	CONFIG_USB_GADGET_PRODUCT_NUM

#define ROCKCHIP_DEVICE_SETTINGS \
		"stdout=serial\0" \
		"stderr=serial\0"

#endif /* __RKDEV_RK3568_H */
