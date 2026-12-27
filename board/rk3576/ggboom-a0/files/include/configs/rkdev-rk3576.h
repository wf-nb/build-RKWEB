/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * GGBoom A0 (RK3576) - U-Boot web flasher board
 *
 * 和 rkdev.h（RK3588 / DC-A588）、rkdev-rk3568.h（NSY-G68-Plus）的差别只有
 * include 的 SoC 公共头：RK3576 的 SDRAM 基址（0x40000000）、内存布局和
 * ENV_MEM_LAYOUT_SETTINGS 都在 rk3576_common.h 里。
 *
 * board/rockchip/rkdev/Kconfig.rk3576 里按 RKWEB_RK3576 选这份头，
 * SYS_BOARD / SYS_VENDOR 仍是 rkdev / rockchip，板级代码共用。
 */

#ifndef __RKDEV_RK3576_H
#define __RKDEV_RK3576_H

/*
 * rk3576_common.h 里有 `#ifndef ROCKCHIP_DEVICE_SETTINGS`，必须在 include
 * 它之前定义，否则先被它写成空串，这边再定义就是 redefined（-Werror）。
 */
#ifndef ROCKCHIP_DEVICE_SETTINGS
#define ROCKCHIP_DEVICE_SETTINGS \
		"stdout=serial\0" \
		"stderr=serial\0"
#endif

#include <configs/rk3576_common.h>

/* rockchip-common.h overrides CONFIG_BOOTCOMMAND, take it back */
#undef CONFIG_BOOTCOMMAND
#define CONFIG_BOOTCOMMAND	"rkdevboot"

/* rk3576_common.h 已给出 CONFIG_ROCKUSB_G_DNL_PID (0x350e) */

#endif /* __RKDEV_RK3576_H */