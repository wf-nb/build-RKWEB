// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright Contributors to the U-Boot project.
 *
 * rk_gmac_ops ported from linux drivers/net/ethernet/stmicro/stmmac/dwmac-rk.c
 *
 * Ported code is intentionally left as close as possible with linux counter
 * part in order to simplify future porting of fixes and support for other SoCs.
 */

#include <clk.h>
#include <dm.h>
#include <dm/device_compat.h>
#include <net.h>
#include <phy.h>
#include <regmap.h>
#include <reset.h>
#include <syscon.h>
#include <asm/gpio.h>
#include <asm/io.h>
#include <linux/delay.h>

#include "dwc_eth_qos.h"

struct rk_gmac_ops {
	const char *compatible;
	int (*set_to_rgmii)(struct udevice *dev,
			    int tx_delay, int rx_delay);
	int (*set_to_rmii)(struct udevice *dev);
	int (*set_gmac_speed)(struct udevice *dev);
	void (*set_clock_selection)(struct udevice *dev, bool enable);
	void (*integrated_phy_powerup)(struct udevice *dev);
	u32 regs[3];
};

struct rockchip_platform_data {
	struct reset_ctl_bulk resets;
	const struct rk_gmac_ops *ops;
	int id;
	bool clock_input;
	struct reset_ctl phy_reset;
	bool integrated_phy;
	struct regmap *grf;
	struct regmap *php_grf;
};

#define HIWORD_UPDATE(val, mask, shift) \
		((val) << (shift) | (mask) << ((shift) + 16))

#define GRF_BIT(nr)	(BIT(nr) | BIT((nr) + 16))
#define GRF_CLR_BIT(nr)	(BIT((nr) + 16))

#define DELAY_ENABLE(soc, tx, rx) \
	(((tx) ? soc##_GMAC_TXCLK_DLY_ENABLE : soc##_GMAC_TXCLK_DLY_DISABLE) | \
	 ((rx) ? soc##_GMAC_RXCLK_DLY_ENABLE : soc##_GMAC_RXCLK_DLY_DISABLE))

#define DELAY_VALUE(soc, tx, rx) ((((tx) >= 0) ? soc##_GMAC_CLK_TX_DL_CFG(tx) : 0) | (((rx) >= 0) ? soc##_GMAC_CLK_RX_DL_CFG(rx) : 0))

#define RK3538_PHPL_GRF_GMAC_IO_BUF_CON	0x0004
#define RK3538_PHPL_GRF_GMAC_CON	0x0008

#define RK3538_GMAC_CLK_RX_DL_CFG(val)	HIWORD_UPDATE(val, 0x7F, 8)
#define RK3538_GMAC_CLK_TX_DL_CFG(val)	HIWORD_UPDATE(val, 0x7F, 0)
#define RK3538_GMAC_RXCLK_DLY_ENABLE	GRF_BIT(15)
#define RK3538_GMAC_RXCLK_DLY_DISABLE	GRF_CLR_BIT(15)
#define RK3538_GMAC_TXCLK_DLY_ENABLE	GRF_BIT(7)
#define RK3538_GMAC_TXCLK_DLY_DISABLE	GRF_CLR_BIT(7)
#define RK3538_GMAC_PHY_INTF_SEL_RGMII	GRF_CLR_BIT(3)
#define RK3538_GMAC_PHY_INTF_SEL_RMII	GRF_BIT(3)
#define RK3538_GMAC_CLK_SELET_CRU	GRF_CLR_BIT(7)
#define RK3538_GMAC_CLK_SELET_IO	GRF_BIT(7)
#define RK3538_GMAC_CLK_RMII_DIV2	GRF_BIT(5)
#define RK3538_GMAC_CLK_RMII_DIV20	GRF_CLR_BIT(5)
#define RK3538_GMAC_CLK_RGMII_DIV1	\
		(GRF_CLR_BIT(6) | GRF_CLR_BIT(5))
#define RK3538_GMAC_CLK_RGMII_DIV5	\
		(GRF_BIT(6) | GRF_BIT(5))
#define RK3538_GMAC_CLK_RGMII_DIV50	\
		(GRF_BIT(6) | GRF_CLR_BIT(5))
#define RK3538_GMAC_CLK_RMII_GATE	GRF_BIT(4)
#define RK3538_GMAC_CLK_RMII_NOGATE	GRF_CLR_BIT(4)

#define RK3538_VO_GRF_MAC_CON		0x0044

#define RK3538_MAC_PHY_INTF_SEL_RMII	GRF_BIT(3)
#define RK3538_MAC_CLK_RMII_GATE	GRF_BIT(4)
#define RK3538_MAC_CLK_RMII_NOGATE	GRF_CLR_BIT(4)
#define RK3538_MAC_CLK_RMII_DIV2	GRF_BIT(5)
#define RK3538_MAC_CLK_RMII_DIV20	GRF_CLR_BIT(5)
#define RV1126B_GMAC_RKMACPHY_ENABLE	GRF_BIT(15)
#define RV1126B_GMAC_RKMACPHY_DISABLE	GRF_CLR_BIT(15)

#define RK3538_VO_GRF_RKMACPHY_CON0	0x004c
#define RK3538_VO_GRF_RKMACPHY_CON1	0x0050
#define RK3538_VO_GRF_RKMACPHY_CON2	0x0054

#define RK3538_RKMACPHY_PHY_ID		(0x200680 << 5)
#define RK3538_RKMACPHY_PHY_ADDR	0x2

#define RK3538_RKMACPHY_PHY_REVISION	(0x1 << 6)
#define RK3538_RKMACPHY_PHY_MODEL	(0X10 << 0)

#define RK3538_RKMACPHY_DISABLE		0
#define RK3538_RKMACPHY_ENABLE		BIT(31)

#define RK3538_RKMACPHY_CLK_SEL_INPUT	0
#define RK3538_RKMACPHY_CLK_SEL_OUTPUT	BIT(8)

#define RK3538_RKMACPHY_CLK_24M		0
#define RK3538_RKMACPHY_CLK_50M		BIT(11)

static int rk3538_set_to_rgmii(struct udevice *dev,
				int tx_delay, int rx_delay)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	regmap_write(data->grf, RK3538_PHPL_GRF_GMAC_CON,
		     RK3538_GMAC_PHY_INTF_SEL_RGMII);

	regmap_write(data->grf, RK3538_PHPL_GRF_GMAC_IO_BUF_CON,
		     DELAY_ENABLE(RK3538, tx_delay, rx_delay));

	regmap_write(data->grf, RK3538_PHPL_GRF_GMAC_IO_BUF_CON,
		     DELAY_VALUE(RK3538, tx_delay, rx_delay));

	return 0;
}

static int rk3538_set_to_rmii(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	unsigned int id = data->id;

	if (data->integrated_phy && id == 1)
		regmap_write(data->grf, RK3538_VO_GRF_MAC_CON,
			     RV1126B_GMAC_RKMACPHY_ENABLE);

	if (id == 1)
		regmap_write(data->grf, RK3538_VO_GRF_MAC_CON,
			     RK3538_MAC_PHY_INTF_SEL_RMII);
	else
		regmap_write(data->grf, RK3538_PHPL_GRF_GMAC_CON,
			     RK3538_GMAC_PHY_INTF_SEL_RMII |
			     RK3538_GMAC_CLK_RMII_DIV2);

	return 0;
}

static int rk3538_set_rgmii_speed(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	unsigned int val = 0;

	switch (eqos->phy->speed) {
	case 10:
		val = RK3538_GMAC_CLK_RGMII_DIV50;
		break;
	case 100:
		val = RK3538_GMAC_CLK_RGMII_DIV5;
		break;
	case 1000:
		val = RK3538_GMAC_CLK_RGMII_DIV1;
		break;
	default:
		return -EINVAL;
	}

	regmap_write(data->grf, RK3538_PHPL_GRF_GMAC_CON, val);
	return 0;
}

static int rk3538_set_rmii_speed(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	unsigned int val, offset, id = data->id;

	switch (eqos->phy->speed) {
	case 10:
		val = (id == 1) ? RK3538_MAC_CLK_RMII_DIV20 :
				  RK3538_GMAC_CLK_RMII_DIV20;
		break;
	case 100:
		val = (id == 1) ? RK3538_MAC_CLK_RMII_DIV2 :
				  RK3538_GMAC_CLK_RMII_DIV2;
		break;
	default:
		return -EINVAL;
	}

	offset = (id == 1) ? RK3538_VO_GRF_MAC_CON : RK3538_PHPL_GRF_GMAC_CON;
	regmap_write(data->grf, offset, val);

	return 0;
}

static int rk3538_set_gmac_speed(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);

	if (pdata->phy_interface == PHY_INTERFACE_MODE_RMII)
		return rk3538_set_rmii_speed(dev);
	else
		return rk3538_set_rgmii_speed(dev);
}

static void rk3538_set_clock_selection(struct udevice *dev,
				       bool enable)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	unsigned int value, id = data->id;

	if (id == 1) {
		value = enable ? RK3538_MAC_CLK_RMII_NOGATE :
				 RK3538_MAC_CLK_RMII_GATE;
		regmap_write(data->grf, RK3538_VO_GRF_MAC_CON, value);
	} else {
		value = data->clock_input ? RK3538_GMAC_CLK_SELET_IO :
					    RK3538_GMAC_CLK_SELET_CRU;
		value |= enable ? RK3538_GMAC_CLK_RMII_NOGATE :
				  RK3538_GMAC_CLK_RMII_GATE;
		regmap_write(data->grf, RK3538_PHPL_GRF_GMAC_CON, value);
	}
}

static void rk3538_integrated_phy_powerup(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	unsigned int value;

	regmap_write(data->grf, RK3538_VO_GRF_RKMACPHY_CON1,
				RK3538_RKMACPHY_DISABLE);
	reset_assert(&data->phy_reset);
	udelay(20);

	value = RK3538_RKMACPHY_CLK_24M;
	value |= data->clock_input ? RK3538_RKMACPHY_CLK_SEL_INPUT :
				     RK3538_RKMACPHY_CLK_SEL_OUTPUT;
	regmap_write(data->grf, RK3538_VO_GRF_RKMACPHY_CON2, value);

	regmap_write(data->grf, RK3538_VO_GRF_RKMACPHY_CON0,
				RK3538_RKMACPHY_PHY_ID | RK3538_RKMACPHY_PHY_ADDR);

	value = RK3538_RKMACPHY_PHY_REVISION | RK3538_RKMACPHY_PHY_MODEL |
		RK3538_RKMACPHY_ENABLE;
	regmap_write(data->grf, RK3538_VO_GRF_RKMACPHY_CON1, value);
	udelay(100);
	reset_deassert(&data->phy_reset);
}

#define RK3568_GRF_GMAC0_CON0		0x0380
#define RK3568_GRF_GMAC0_CON1		0x0384
#define RK3568_GRF_GMAC1_CON0		0x0388
#define RK3568_GRF_GMAC1_CON1		0x038c

/* RK3568_GRF_GMAC0_CON1 && RK3568_GRF_GMAC1_CON1 */
#define RK3568_GMAC_PHY_INTF_SEL_RGMII	\
		(GRF_BIT(4) | GRF_CLR_BIT(5) | GRF_CLR_BIT(6))
#define RK3568_GMAC_PHY_INTF_SEL_RMII	\
		(GRF_CLR_BIT(4) | GRF_CLR_BIT(5) | GRF_BIT(6))
#define RK3568_GMAC_FLOW_CTRL			GRF_BIT(3)
#define RK3568_GMAC_FLOW_CTRL_CLR		GRF_CLR_BIT(3)
#define RK3568_GMAC_RXCLK_DLY_ENABLE		GRF_BIT(1)
#define RK3568_GMAC_RXCLK_DLY_DISABLE		GRF_CLR_BIT(1)
#define RK3568_GMAC_TXCLK_DLY_ENABLE		GRF_BIT(0)
#define RK3568_GMAC_TXCLK_DLY_DISABLE		GRF_CLR_BIT(0)

/* RK3568_GRF_GMAC0_CON0 && RK3568_GRF_GMAC1_CON0 */
#define RK3568_GMAC_CLK_RX_DL_CFG(val)	HIWORD_UPDATE(val, 0x7F, 8)
#define RK3568_GMAC_CLK_TX_DL_CFG(val)	HIWORD_UPDATE(val, 0x7F, 0)

static int rk3568_set_to_rgmii(struct udevice *dev,
			       int tx_delay, int rx_delay)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 con0, con1;

	con0 = (data->id == 1) ? RK3568_GRF_GMAC1_CON0 :
				 RK3568_GRF_GMAC0_CON0;
	con1 = (data->id == 1) ? RK3568_GRF_GMAC1_CON1 :
				 RK3568_GRF_GMAC0_CON1;

	regmap_write(data->grf, con0,
		     RK3568_GMAC_CLK_RX_DL_CFG(rx_delay) |
		     RK3568_GMAC_CLK_TX_DL_CFG(tx_delay));

	regmap_write(data->grf, con1,
		     RK3568_GMAC_PHY_INTF_SEL_RGMII |
		     DELAY_ENABLE(RK3568, tx_delay, rx_delay));

	return 0;
}

static int rk3568_set_to_rmii(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 con1;

	con1 = (data->id == 1) ? RK3568_GRF_GMAC1_CON1 :
				 RK3568_GRF_GMAC0_CON1;
	regmap_write(data->grf, con1, RK3568_GMAC_PHY_INTF_SEL_RMII);

	return 0;
}

static void g68_gmac_clk_force(void);

static int rk3568_set_gmac_speed(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	ulong rate;
	int ret;

	switch (eqos->phy->speed) {
	case SPEED_10:
		rate = 2500000;
		break;
	case SPEED_100:
		rate = 25000000;
		break;
	case SPEED_1000:
		rate = 125000000;
		break;
	default:
		return -EINVAL;
	}

	ret = clk_set_rate(&eqos->clk_tx, rate);
	if (ret < 0)
		return ret;

	/*
	 * G68：SCLK_GMAC0_RX_TX 带 CLK_SET_RATE_PARENT，上面这次 set_rate
	 * 会把 CLKSEL_CON(31) 的 mux 重新指到 tx_div50/tx_div5（TX 时钟
	 * 掉到 2.5M/25M，MTL TX FIFO 排不出去、DMA 拿不到描述符，
	 * 表现就是 "eqos: TX timeout ... recovering"），所以这里再压一次。
	 */
	g68_gmac_clk_force();

	return 0;
}

#define RK3572_VCCIO0_3_VO_IOC_CON1		0x10608
#define RK3572_VCCIO1_2_4_VI_IOC_CON1		0x12604
#define RK3572_VCCIO5_6_IOC_MISC0		0x14630

#define RK3572_GMAC_RXCLK_DLY_ENABLE		GRF_BIT(15)
#define RK3572_GMAC_RXCLK_DLY_DISABLE		GRF_CLR_BIT(15)
#define RK3572_GMAC_TXCLK_DLY_ENABLE		GRF_BIT(7)
#define RK3572_GMAC_TXCLK_DLY_DISABLE		GRF_CLR_BIT(7)

#define RK3572_GMAC_CLK_RX_DL_CFG(val)		HIWORD_UPDATE(val, 0x7F, 8)
#define RK3572_GMAC_CLK_TX_DL_CFG(val)		HIWORD_UPDATE(val, 0x7F, 0)

#define RK3572_PHP_GRF_GMAC0_CON		0x0070
#define RK3572_NVM0_GRF_GMAC1_CON		0x0020

#define RK3572_GMAC_RMII_MODE			\
		(GRF_BIT(3) | GRF_CLR_BIT(9) | GRF_CLR_BIT(10) | GRF_BIT(11))
#define RK3572_GMAC_RGMII_MODE			\
		(GRF_CLR_BIT(3) | GRF_BIT(9) | GRF_CLR_BIT(10) | GRF_CLR_BIT(11))

#define RK3572_GMAC_CLK_SELECT_IO		GRF_BIT(7)
#define RK3572_GMAC_CLK_SELECT_CRU		GRF_CLR_BIT(7)

#define RK3572_GMAC_CLK_RMII_DIV2		GRF_BIT(5)
#define RK3572_GMAC_CLK_RMII_DIV20		GRF_CLR_BIT(5)

#define RK3572_GMAC_CLK_RGMII_DIV1		\
		(GRF_CLR_BIT(6) | GRF_CLR_BIT(5))
#define RK3572_GMAC_CLK_RGMII_DIV5		\
		(GRF_BIT(6) | GRF_BIT(5))
#define RK3572_GMAC_CLK_RGMII_DIV50 		\
		(GRF_BIT(6) | GRF_CLR_BIT(5))

#define RK3572_GMAC_CLK_RMII_GATE		GRF_BIT(4)
#define RK3572_GMAC_CLK_RMII_NOGATE		GRF_CLR_BIT(4)

static int rk3572_set_to_rgmii(struct udevice *dev,
			       int tx_delay, int rx_delay)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 offset_con;

	offset_con = data->id == 1 ? RK3572_NVM0_GRF_GMAC1_CON :
				     RK3572_PHP_GRF_GMAC0_CON;

	regmap_write(data->grf, offset_con, RK3572_GMAC_RGMII_MODE);

	if (data->id == 1) {
		/* m0 && m1 */
		regmap_write(data->php_grf, RK3572_VCCIO0_3_VO_IOC_CON1,
					    DELAY_VALUE(RK3572, tx_delay, rx_delay) |
					    DELAY_ENABLE(RK3572, tx_delay, rx_delay));
		regmap_write(data->php_grf, RK3572_VCCIO5_6_IOC_MISC0,
					    DELAY_VALUE(RK3572, tx_delay, rx_delay) |
					    DELAY_ENABLE(RK3572, tx_delay, rx_delay));
	} else {
		regmap_write(data->php_grf, RK3572_VCCIO1_2_4_VI_IOC_CON1,
					    DELAY_VALUE(RK3572, tx_delay, rx_delay) |
					    DELAY_ENABLE(RK3572, tx_delay, rx_delay));
	}

	return 0;
}

static int rk3572_set_to_rmii(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 offset_con;

	offset_con = data->id == 1 ? RK3572_NVM0_GRF_GMAC1_CON :
				     RK3572_PHP_GRF_GMAC0_CON;

	regmap_write(data->grf, offset_con, RK3572_GMAC_RMII_MODE);

	return 0;
}

static int rk3572_set_gmac_speed(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 val = 0, offset_con;

	switch (eqos->phy->speed) {
	case SPEED_10:
		if (eqos->phy->interface == PHY_INTERFACE_MODE_RMII)
			val = RK3572_GMAC_CLK_RMII_DIV20;
		else
			val = RK3572_GMAC_CLK_RGMII_DIV50;
		break;
	case SPEED_100:
		if (eqos->phy->interface == PHY_INTERFACE_MODE_RMII)
			val = RK3572_GMAC_CLK_RMII_DIV2;
		else
			val = RK3572_GMAC_CLK_RGMII_DIV5;
		break;
	case SPEED_1000:
		if (eqos->phy->interface != PHY_INTERFACE_MODE_RMII)
			val = RK3572_GMAC_CLK_RGMII_DIV1;
		else
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	offset_con = data->id == 1 ? RK3572_NVM0_GRF_GMAC1_CON :
				     RK3572_PHP_GRF_GMAC0_CON;

	regmap_write(data->grf, offset_con, val);

	return 0;
}

static void rk3572_set_clock_selection(struct udevice *dev, bool enable)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 offset_con, val;

	val = data->clock_input ? RK3572_GMAC_CLK_SELECT_IO :
				  RK3572_GMAC_CLK_SELECT_CRU;

	val |= enable ? RK3572_GMAC_CLK_RMII_NOGATE :
			RK3572_GMAC_CLK_RMII_GATE;

	offset_con = data->id == 1 ? RK3572_NVM0_GRF_GMAC1_CON :
				     RK3572_PHP_GRF_GMAC0_CON;

	regmap_write(data->grf, offset_con, val);
}

/* VCCIO0_1_3_IOC */
#define RK3576_VCCIO0_1_3_IOC_CON2		0x6408
#define RK3576_VCCIO0_1_3_IOC_CON3		0x640c
#define RK3576_VCCIO0_1_3_IOC_CON4		0x6410
#define RK3576_VCCIO0_1_3_IOC_CON5		0x6414

#define RK3576_GMAC_RXCLK_DLY_ENABLE		GRF_BIT(15)
#define RK3576_GMAC_RXCLK_DLY_DISABLE		GRF_CLR_BIT(15)
#define RK3576_GMAC_TXCLK_DLY_ENABLE		GRF_BIT(7)
#define RK3576_GMAC_TXCLK_DLY_DISABLE		GRF_CLR_BIT(7)

#define RK3576_GMAC_CLK_RX_DL_CFG(val)		HIWORD_UPDATE(val, 0x7F, 8)
#define RK3576_GMAC_CLK_TX_DL_CFG(val)		HIWORD_UPDATE(val, 0x7F, 0)

/* SDGMAC_GRF */
#define RK3576_GRF_GMAC_CON0			0x0020
#define RK3576_GRF_GMAC_CON1			0x0024

#define RK3576_GMAC_RMII_MODE			GRF_BIT(3)
#define RK3576_GMAC_RGMII_MODE			GRF_CLR_BIT(3)

#define RK3576_GMAC_CLK_SELECT_IO		GRF_BIT(7)
#define RK3576_GMAC_CLK_SELECT_CRU		GRF_CLR_BIT(7)

#define RK3576_GMAC_CLK_RMII_DIV2		GRF_BIT(5)
#define RK3576_GMAC_CLK_RMII_DIV20		GRF_CLR_BIT(5)

#define RK3576_GMAC_CLK_RGMII_DIV1		\
			(GRF_CLR_BIT(6) | GRF_CLR_BIT(5))
#define RK3576_GMAC_CLK_RGMII_DIV5		\
			(GRF_BIT(6) | GRF_BIT(5))
#define RK3576_GMAC_CLK_RGMII_DIV50		\
			(GRF_BIT(6) | GRF_CLR_BIT(5))

#define RK3576_GMAC_CLK_RMII_GATE		GRF_BIT(4)
#define RK3576_GMAC_CLK_RMII_NOGATE		GRF_CLR_BIT(4)

static int rk3576_set_to_rgmii(struct udevice *dev,
			       int tx_delay, int rx_delay)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 offset_con;

	offset_con = data->id == 1 ? RK3576_GRF_GMAC_CON1 :
				     RK3576_GRF_GMAC_CON0;

	regmap_write(data->grf, offset_con, RK3576_GMAC_RGMII_MODE);

	offset_con = data->id == 1 ? RK3576_VCCIO0_1_3_IOC_CON4 :
				     RK3576_VCCIO0_1_3_IOC_CON2;

	/* m0 && m1 delay enabled */
	regmap_write(data->php_grf, offset_con,
		     DELAY_ENABLE(RK3576, tx_delay, rx_delay));
	regmap_write(data->php_grf, offset_con + 0x4,
		     DELAY_ENABLE(RK3576, tx_delay, rx_delay));

	/* m0 && m1 delay value */
	regmap_write(data->php_grf, offset_con,
		     RK3576_GMAC_CLK_TX_DL_CFG(tx_delay) |
		     RK3576_GMAC_CLK_RX_DL_CFG(rx_delay));
	regmap_write(data->php_grf, offset_con + 0x4,
		     RK3576_GMAC_CLK_TX_DL_CFG(tx_delay) |
		     RK3576_GMAC_CLK_RX_DL_CFG(rx_delay));

	return 0;
}

static int rk3576_set_to_rmii(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 offset_con;

	offset_con = data->id == 1 ? RK3576_GRF_GMAC_CON1 :
				     RK3576_GRF_GMAC_CON0;

	regmap_write(data->grf, offset_con, RK3576_GMAC_RMII_MODE);

	return 0;
}

static int rk3576_set_gmac_speed(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 val = 0, offset_con;

	switch (eqos->phy->speed) {
	case SPEED_10:
		if (pdata->phy_interface == PHY_INTERFACE_MODE_RMII)
			val = RK3576_GMAC_CLK_RMII_DIV20;
		else
			val = RK3576_GMAC_CLK_RGMII_DIV50;
		break;
	case SPEED_100:
		if (pdata->phy_interface == PHY_INTERFACE_MODE_RMII)
			val = RK3576_GMAC_CLK_RMII_DIV2;
		else
			val = RK3576_GMAC_CLK_RGMII_DIV5;
		break;
	case SPEED_1000:
		if (pdata->phy_interface != PHY_INTERFACE_MODE_RMII)
			val = RK3576_GMAC_CLK_RGMII_DIV1;
		else
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	offset_con = data->id == 1 ? RK3576_GRF_GMAC_CON1 :
				     RK3576_GRF_GMAC_CON0;

	regmap_write(data->grf, offset_con, val);

	return 0;
}

static void rk3576_set_clock_selection(struct udevice *dev, bool enable)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	u32 val = data->clock_input ? RK3576_GMAC_CLK_SELECT_IO :
				      RK3576_GMAC_CLK_SELECT_CRU;
	u32 offset_con;

	val |= enable ? RK3576_GMAC_CLK_RMII_NOGATE :
			RK3576_GMAC_CLK_RMII_GATE;

	offset_con = data->id == 1 ? RK3576_GRF_GMAC_CON1 :
				     RK3576_GRF_GMAC_CON0;

	regmap_write(data->grf, offset_con, val);
}

#define RK3588_DELAY_ENABLE(id, tx, rx) \
	(((tx) ? RK3588_GMAC_TXCLK_DLY_ENABLE(id) : RK3588_GMAC_TXCLK_DLY_DISABLE(id)) | \
	 ((rx) ? RK3588_GMAC_RXCLK_DLY_ENABLE(id) : RK3588_GMAC_RXCLK_DLY_DISABLE(id)))

/* sys_grf */
#define RK3588_GRF_GMAC_CON7			0x031c
#define RK3588_GRF_GMAC_CON8			0x0320
#define RK3588_GRF_GMAC_CON9			0x0324

#define RK3588_GMAC_RXCLK_DLY_ENABLE(id)	GRF_BIT(2 * (id) + 3)
#define RK3588_GMAC_RXCLK_DLY_DISABLE(id)	GRF_CLR_BIT(2 * (id) + 3)
#define RK3588_GMAC_TXCLK_DLY_ENABLE(id)	GRF_BIT(2 * (id) + 2)
#define RK3588_GMAC_TXCLK_DLY_DISABLE(id)	GRF_CLR_BIT(2 * (id) + 2)

#define RK3588_GMAC_CLK_RX_DL_CFG(val)		HIWORD_UPDATE(val, 0xFF, 8)
#define RK3588_GMAC_CLK_TX_DL_CFG(val)		HIWORD_UPDATE(val, 0xFF, 0)

/* php_grf */
#define RK3588_GRF_GMAC_CON0			0x0008
#define RK3588_GRF_CLK_CON1			0x0070

#define RK3588_GMAC_PHY_INTF_SEL_RGMII(id)	\
	(GRF_BIT(3 + (id) * 6) | GRF_CLR_BIT(4 + (id) * 6) | GRF_CLR_BIT(5 + (id) * 6))
#define RK3588_GMAC_PHY_INTF_SEL_RMII(id)	\
	(GRF_CLR_BIT(3 + (id) * 6) | GRF_CLR_BIT(4 + (id) * 6) | GRF_BIT(5 + (id) * 6))

#define RK3588_GMAC_CLK_RMII_MODE(id)		GRF_BIT(5 * (id))
#define RK3588_GMAC_CLK_RGMII_MODE(id)		GRF_CLR_BIT(5 * (id))

#define RK3588_GMAC_CLK_SELET_CRU(id)		GRF_BIT(5 * (id) + 4)
#define RK3588_GMAC_CLK_SELET_IO(id)		GRF_CLR_BIT(5 * (id) + 4)

#define RK3588_GMAC_CLK_RMII_DIV2(id)		GRF_BIT(5 * (id) + 2)
#define RK3588_GMAC_CLK_RMII_DIV20(id)		GRF_CLR_BIT(5 * (id) + 2)

#define RK3588_GMAC_CLK_RGMII_DIV1(id)		\
			(GRF_CLR_BIT(5 * (id) + 2) | GRF_CLR_BIT(5 * (id) + 3))
#define RK3588_GMAC_CLK_RGMII_DIV5(id)		\
			(GRF_BIT(5 * (id) + 2) | GRF_BIT(5 * (id) + 3))
#define RK3588_GMAC_CLK_RGMII_DIV50(id)		\
			(GRF_CLR_BIT(5 * (id) + 2) | GRF_BIT(5 * (id) + 3))

#define RK3588_GMAC_CLK_RMII_GATE(id)		GRF_BIT(5 * (id) + 1)
#define RK3588_GMAC_CLK_RMII_NOGATE(id)		GRF_CLR_BIT(5 * (id) + 1)

static int rk3588_set_to_rgmii(struct udevice *dev,
			       int tx_delay, int rx_delay)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 offset_con, id = data->id;

	offset_con = data->id == 1 ? RK3588_GRF_GMAC_CON9 :
				     RK3588_GRF_GMAC_CON8;

	regmap_write(data->php_grf, RK3588_GRF_GMAC_CON0,
		     RK3588_GMAC_PHY_INTF_SEL_RGMII(id));

	regmap_write(data->php_grf, RK3588_GRF_CLK_CON1,
		     RK3588_GMAC_CLK_RGMII_MODE(id));

	regmap_write(data->grf, RK3588_GRF_GMAC_CON7,
		     RK3588_DELAY_ENABLE(id, tx_delay, rx_delay));

	regmap_write(data->grf, offset_con,
		     RK3588_GMAC_CLK_RX_DL_CFG(rx_delay) |
		     RK3588_GMAC_CLK_TX_DL_CFG(tx_delay));

	return 0;
}

static int rk3588_set_to_rmii(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	regmap_write(data->php_grf, RK3588_GRF_GMAC_CON0,
		     RK3588_GMAC_PHY_INTF_SEL_RMII(data->id));

	regmap_write(data->php_grf, RK3588_GRF_CLK_CON1,
		     RK3588_GMAC_CLK_RMII_MODE(data->id));

	return 0;
}

static int rk3588_set_gmac_speed(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	u32 val = 0, id = data->id;

	switch (eqos->phy->speed) {
	case SPEED_10:
		if (pdata->phy_interface == PHY_INTERFACE_MODE_RMII)
			val = RK3588_GMAC_CLK_RMII_DIV20(id);
		else
			val = RK3588_GMAC_CLK_RGMII_DIV50(id);
		break;
	case SPEED_100:
		if (pdata->phy_interface == PHY_INTERFACE_MODE_RMII)
			val = RK3588_GMAC_CLK_RMII_DIV2(id);
		else
			val = RK3588_GMAC_CLK_RGMII_DIV5(id);
		break;
	case SPEED_1000:
		if (pdata->phy_interface != PHY_INTERFACE_MODE_RMII)
			val = RK3588_GMAC_CLK_RGMII_DIV1(id);
		else
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	regmap_write(data->php_grf, RK3588_GRF_CLK_CON1, val);

	return 0;
}

static void rk3588_set_clock_selection(struct udevice *dev, bool enable)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	u32 val = data->clock_input ? RK3588_GMAC_CLK_SELET_IO(data->id) :
				      RK3588_GMAC_CLK_SELET_CRU(data->id);

	val |= enable ? RK3588_GMAC_CLK_RMII_NOGATE(data->id) :
			RK3588_GMAC_CLK_RMII_GATE(data->id);

	regmap_write(data->php_grf, RK3588_GRF_CLK_CON1, val);
}

static const struct rk_gmac_ops rk_gmac_ops[] = {
	{
		.compatible = "rockchip,rk3538-gmac",
		.set_to_rgmii = rk3538_set_to_rgmii,
		.set_to_rmii = rk3538_set_to_rmii,
		.set_gmac_speed = rk3538_set_gmac_speed,
		.set_clock_selection = rk3538_set_clock_selection,
		.integrated_phy_powerup = rk3538_integrated_phy_powerup,
		.regs = {
			0xfdd80000, /* gmac */
			0xfdb50000, /* mac */
			0x0, /* sentinel */
		},
	},
	{
		.compatible = "rockchip,rk3568-gmac",
		.set_to_rgmii = rk3568_set_to_rgmii,
		.set_to_rmii = rk3568_set_to_rmii,
		.set_gmac_speed = rk3568_set_gmac_speed,
		.regs = {
			0xfe2a0000, /* gmac0 */
			0xfe010000, /* gmac1 */
			0x0, /* sentinel */
		},
	},
	{
		.compatible = "rockchip,rk3572-gmac",
		.set_to_rgmii = rk3572_set_to_rgmii,
		.set_to_rmii = rk3572_set_to_rmii,
		.set_gmac_speed = rk3572_set_gmac_speed,
		.set_clock_selection = rk3572_set_clock_selection,
		.regs = {
			0x29d20000, /* gmac0 */
			0x2a040000, /* gmac1 */
			0x0, /* sentinel */
		},
	},
	{
		.compatible = "rockchip,rk3576-gmac",
		.set_to_rgmii = rk3576_set_to_rgmii,
		.set_to_rmii = rk3576_set_to_rmii,
		.set_gmac_speed = rk3576_set_gmac_speed,
		.set_clock_selection = rk3576_set_clock_selection,
		.regs = {
			0x2a220000, /* gmac0 */
			0x2a230000, /* gmac1 */
			0x0, /* sentinel */
		},
	},
	{
		.compatible = "rockchip,rk3588-gmac",
		.set_to_rgmii = rk3588_set_to_rgmii,
		.set_to_rmii = rk3588_set_to_rmii,
		.set_gmac_speed = rk3588_set_gmac_speed,
		.set_clock_selection = rk3588_set_clock_selection,
		.regs = {
			0xfe1b0000, /* gmac0 */
			0xfe1c0000, /* gmac1 */
			0x0, /* sentinel */
		},
	},
	{ }
};

static const struct rk_gmac_ops *get_rk_gmac_ops(struct udevice *dev)
{
	const struct rk_gmac_ops *ops = rk_gmac_ops;

	while (ops->compatible) {
		if (device_is_compatible(dev, ops->compatible))
			return ops;
		ops++;
	}

	return NULL;
}

static int eqos_probe_resources_rk(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data;
	const char *clock_in_out;
	int reset_flags = GPIOD_IS_OUT | GPIOD_IS_OUT_ACTIVE;
	struct ofnode_phandle_args args;
	struct udevice *phydev;
	int ret;

	ret = eqos_get_base_addr_dt(dev);
	if (ret) {
		dev_err(dev, "eqos_get_base_addr_dt failed: %d\n", ret);
		return ret;
	}

	data = calloc(1, sizeof(struct rockchip_platform_data));
	if (!data)
		return -ENOMEM;

	data->ops = get_rk_gmac_ops(dev);
	if (!data->ops) {
		ret = -EINVAL;
		goto err_free;
	}

	for (int i = 0; data->ops->regs[i]; i++) {
		if (data->ops->regs[i] == (u32)eqos->regs) {
			data->id = i;
			break;
		}
	}

	pdata->priv_pdata = data;
	pdata->phy_interface = eqos->config->interface(dev);
	pdata->max_speed = eqos->max_speed;

	if (pdata->phy_interface == PHY_INTERFACE_MODE_NA) {
		pr_err("Invalid PHY interface\n");
		ret = -EINVAL;
		goto err_free;
	}

	data->grf = syscon_regmap_lookup_by_phandle(dev, "rockchip,grf");
	if (IS_ERR(data->grf)) {
		dev_err(dev, "Missing rockchip,grf property\n");
		ret = -EINVAL;
		goto err_free;
	}

	if (device_is_compatible(dev, "rockchip,rk3588-gmac") ||
	    device_is_compatible(dev, "rockchip,rk3576-gmac") ||
	    device_is_compatible(dev, "rockchip,rk3572-gmac")) {
		data->php_grf =
			syscon_regmap_lookup_by_phandle(dev, "rockchip,php-grf");
		if (IS_ERR(data->php_grf)) {
			struct regmap *err_map = data->php_grf;
			ofnode n;
			u32 ph = 0;
			int e2;

			/*
			 * phandle 走不通时（dtb 里属性被裁掉、或 syscon 节点没绑上），
			 * 退回按 compatible 找 php-grf 节点，别让整块网卡 probe 失败。
			 */
			e2 = ofnode_read_u32(dev_ofnode(dev), "rockchip,php-grf", &ph);
			n = ofnode_by_compatible(ofnode_null(), "rockchip,rk3588-php-grf");
			if (!ofnode_valid(n))
				n = ofnode_by_compatible(ofnode_null(), "rockchip,php-grf");
			data->php_grf = ofnode_valid(n) ?
				syscon_node_to_regmap(n) : ERR_PTR(-ENODEV);
			dev_err(dev, "php-grf phandle err %ld, prop %d ph 0x%x, fallback %s\n",
				(long)PTR_ERR(err_map), e2, ph,
				IS_ERR(data->php_grf) ? "failed" : "ok");
			if (IS_ERR(data->php_grf)) {
				dev_err(dev, "Missing rockchip,php-grf property\n");
				ret = -EINVAL;
				goto err_free;
			}
		}
	}

	ret = reset_get_bulk(dev, &data->resets);
	if (ret < 0)
		goto err_free;

	reset_assert_bulk(&data->resets);

	ret = clk_get_by_name(dev, "stmmaceth", &eqos->clk_master_bus);
	if (ret) {
		dev_dbg(dev, "clk_get_by_name(stmmaceth) failed: %d", ret);
		goto err_release_resets;
	}

	if (device_is_compatible(dev, "rockchip,rk3568-gmac")) {
		ret = clk_get_by_name(dev, "clk_mac_speed", &eqos->clk_tx);
		if (ret) {
			dev_dbg(dev, "clk_get_by_name(clk_mac_speed) failed: %d", ret);
			goto err_release_resets;
		}
	}

	clock_in_out = dev_read_string(dev, "clock_in_out");
	if (clock_in_out && !strcmp(clock_in_out, "input"))
		data->clock_input = true;
	else
		data->clock_input = false;

	/* snps,reset props are deprecated, do bare minimum to support them */
	if (dev_read_bool(dev, "snps,reset-active-low"))
		reset_flags |= GPIOD_ACTIVE_LOW;

	dev_read_u32_array(dev, "snps,reset-delays-us", eqos->reset_delays, 3);

	gpio_request_by_name(dev, "snps,reset-gpio", 0,
			     &eqos->phy_reset_gpio, reset_flags);

	/* If phy-handle property is passed from DT, use it as the PHY */
	ret = dev_read_phandle_with_args(dev, "phy-handle", NULL, 0, 0, &args);
	if (ret) {
		printf("Cannot get phy phandle: ret=%d\n", ret);
		data->integrated_phy = dev_read_bool(dev, "phy-is-integrated");
	} else {
		data->integrated_phy = ofnode_read_bool(args.node, "phy-is-integrated");
	}

	if (data->integrated_phy) {
		ret = reset_get_by_name(dev, "mac-phy", &data->phy_reset);
		if (ret) {
			ret = uclass_get_device_by_ofnode(UCLASS_ETH_PHY, args.node, &phydev);
			if (ret) {
				printf("Get phydev by ofnode failed: err=%d\n", ret);
				return ret;
			}

			ret = reset_get_by_index(phydev, 0, &data->phy_reset);
			if (ret) {
				printf("No PHY reset control found: ret=%d\n", ret);
				return ret;
			}
		}
	}
	return 0;

err_release_resets:
	reset_release_bulk(&data->resets);
err_free:
	free(data);

	return ret;
}

static int eqos_remove_resources_rk(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	if (dm_gpio_is_valid(&eqos->phy_reset_gpio))
		dm_gpio_free(dev, &eqos->phy_reset_gpio);

	reset_release_bulk(&data->resets);
	free(data);

	return 0;
}

static int eqos_stop_resets_rk(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	return reset_assert_bulk(&data->resets);
}

/*
 * G68 适配（2026-12-13）：WAN 口挂在 RTL8367S 的 EXT2(RGMII) 扩展口上，
 * RK3568 的 GMAC 在这个配置下需要交换机提供 125M 的 RXC 才能完成
 * DMA 软复位（DMA_MODE.SWR 靠外部时钟才能自清）。
 * 本板 MDIO 地址 = 29（板级 dts 的 realtek,id = <29>）。
 * 传输协议取自 Linux drivers/net/dsa/realtek/realtek-mdio.c：
 *   写: 31=0x0E, 23=reg, 24=val, 21=0x03
 *   读: 31=0x0E, 23=reg, 21=0x01, 读 25
 * EXT2 寄存器取自 rtl8365mb.c：
 *   0x13C3 DIGITAL_INTERFACE_SELECT(bit[3:0]=1 RGMII)
 *   0x13C4 DIGITAL_INTERFACE_FORCE(bit12 EN, b7 NWAY, b6/b5 TX/RXPAUSE,
 *          b4 LINK, b2 DUPLEX, b[1:0] SPEED=2->1000M)
 *   0x13C5 EXT_RGMXF(b[2:0] RXdelay, b3 TXdelay)
 */
#define G68_MDIO_ADDR	((void *)0xfe2a0200)
#define G68_MDIO_DATA	((void *)0xfe2a0204)
#define G68_SW_MDIO_ADDR	29

static int g68_mdio_wait(void)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (!(readl(G68_MDIO_ADDR) & 0x1))
			return 0;
		udelay(20);
	}

	return -1;
}

static void g68_mdio_wr(u32 pa, u32 reg, u32 val)
{
	g68_mdio_wait();
	writel(val & 0xffff, G68_MDIO_DATA);
	writel(((pa & 0x1f) << 21) | ((reg & 0x1f) << 16) |
		       (5u << 8) | (1u << 2) | 1u, G68_MDIO_ADDR);
	udelay(20);
	g68_mdio_wait();
}

static u32 g68_mdio_rd(u32 pa, u32 reg)
{
	u32 v;

	g68_mdio_wait();
	v = readl(G68_MDIO_ADDR) & (1u << 4);	/* 保留 SKAP */
	v |= ((pa & 0x1f) << 21) | ((reg & 0x1f) << 16) |
	     (5u << 8) | (3u << 2) | 1u;
	writel(v, G68_MDIO_ADDR);
	udelay(20);

	if (g68_mdio_wait())
		return 0xdead;

	return readl(G68_MDIO_DATA) & 0xffff;
}

static void g68_rtl_wr(u32 reg, u32 val)
{
	g68_mdio_wr(G68_SW_MDIO_ADDR, 31, 0x000e);
	g68_mdio_wr(G68_SW_MDIO_ADDR, 23, reg & 0xffff);
	g68_mdio_wr(G68_SW_MDIO_ADDR, 24, val & 0xffff);
	g68_mdio_wr(G68_SW_MDIO_ADDR, 21, 0x0003);
	udelay(50);
}

static u32 g68_rtl_rd(u32 reg)
{
	g68_mdio_wr(G68_SW_MDIO_ADDR, 31, 0x000e);
	g68_mdio_wr(G68_SW_MDIO_ADDR, 23, reg & 0xffff);
	g68_mdio_wr(G68_SW_MDIO_ADDR, 21, 0x0001);
	udelay(50);

	return g68_mdio_rd(G68_SW_MDIO_ADDR, 25);
}

/*
 * 把 GMAC 的时钟树硬压到内部 cpll_125m，并打开 PHP/GMAC 的门。
 * 之所以要独立成一个可以在多处重复调用的函数：clk 框架里的
 * SCLK_GMAC0_RX_TX 带 CLK_SET_RATE_PARENT，driver 每次 adjust_link 调
 * clk_set_rate(125M) 都可能把 mux 重新指到 tx_div50/tx_div5 上
 * （TX 时钟变成 2.5M/25M），所以“最后一次说话”必须是这里。
 */
static void g68_gmac_clk_force(void)
{
	void *cru = (void *)0xfdd20000;
	u32 v;

	/* aclk/hclk/pclk_php（CLKGATE_CON(14) bit8/9/10）+ gmac0 六个门 */
	writel(((0x7u << 8) << 16) | 0, cru + 0x338);
	writel(((0x1F30u) << 16) | 0, cru + 0x33C);

	/* aclk_php 选 gpll300（CLKSEL_CON(30) bit[1:0]） */
	v = readl(cru + 0x178);
	writel(v & ~0x3u, cru + 0x178);

	/* CLKSEL_CON(31)：mac0_2top=cpll_125m, gmac0=clk_mac0_2top,
	 * rgmii_speed=clk_gmac0, rx_tx=rgmii_speed
	 */
	v = readl(cru + 0x17C);
	writel(v & ~((0x3u << 8) | (0x1u << 2) | (0x3u << 4) | 0x3u),
	       cru + 0x17C);
}

static int eqos_start_resets_rk(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	int ret;

	ret = reset_deassert_bulk(&data->resets);
	if (ret)
		return ret;

	/*
	 * G68 适配（2026-12-13 实测）：这棵树里 rk3568_clk_ops 没有 .enable，
	 * clk_enable() 是空操作。上板已确认：
	 *   复位映射正确（拉 0x434 bit7，MAC_VER 立刻变 0x00000000），
	 *   但 DMA_MODE.SWR 一直清不掉 => DMA/TX 时钟域没有真的跑起来。
	 * 三个候选按 Linux drivers/clk/rockchip/clk-rk3568.c + clk.h 精确定位：
	 *   aclk_gmac0/pclk_gmac0/clk_mac0_2top = CLKGATE_CON(15)=0x33C bit5/6/7
	 *   aclk_php/hclk_php/pclk_php         = CLKGATE_CON(14)=0x338 bit8/9/10
	 *   SCLK_GMAC0 mux / mac0_2top mux     = CLKSEL_CON(31)=0x17C
	 *                                        bit2 / bit[9:8] / bit[5:4] / bit[1:0]
	 * 板级 dts 的 assigned-clock-parents 只给 SCLK_GMAC0_RX_TX 一个父时钟，
	 * SCLK_GMAC0 自己仍停在 BootROM 值 gmac0_clkin（本板没有外部 125M），
	 * 所以这里直接把 mux 全部强制到 cpll_125m 内部源。
	 */
	{
		static int g68_dbg;
		void *cru = (void *)0xfdd20000;

		if (g68_dbg < 2)
			printf("g68: SEL30=0x%08x SEL31=0x%08x CPLL%08x/%08x VER=0x%08x MODE=0x%08x\n",
			       readl(cru + 0x178), readl(cru + 0x17C),
			       readl(cru + 0x60), readl(cru + 0x64),	/* CON0/CON1 */
			       readl((void *)0xfe2a0110), readl((void *)0xfe2a1000));

		/* 1)-3) 时钟门 + mux 全部压到 cpll_125m */
		g68_gmac_clk_force();
		udelay(200);

		if (g68_dbg < 2) {
			/*
			 * 5) RTL8367S：把 EXT2 口切成 RGMII 并强制 1000M 建链。
			 *    有了这条，交换机才会往 GMAC 送 125M RXC，
			 *    DMA 软复位才可能自清。
			 */
			u32 id, ver, sel, rgmxf;

			id = g68_rtl_rd(0x1300);
			ver = g68_rtl_rd(0x1301);
			printf("g68: switch id=0x%04x ver=0x%04x\n", id, ver);

			if (id != 0xffff && id != 0xdead) {
				sel = g68_rtl_rd(0x13c3);
				g68_rtl_wr(0x13c3, (sel & ~0xfu) | 0x1);
				rgmxf = g68_rtl_rd(0x13c5);
				g68_rtl_wr(0x13c5, 0);
				g68_rtl_wr(0x13c4, 0x1076);
				udelay(20000);

				printf("g68: ext2 sel %04x->%04x force %04x rgmxf %04x\n",
				       sel, g68_rtl_rd(0x13c3),
				       g68_rtl_rd(0x13c4), rgmxf);
			}

			/* 6) 再试一次 SWR */
			writel(0xffff0000, (void *)0xfe2a1000);
			udelay(100);
			setbits_le32((void *)0xfe2a1000, 0x1);
			udelay(20000);
			printf("g68: SWR retry    -> MODE=0x%08x VER=0x%08x\n",
			       readl((void *)0xfe2a1000), readl((void *)0xfe2a0110));

			g68_dbg++;
		}
	}

	return 0;
}

static int eqos_stop_clks_rk(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	if (data->ops->set_clock_selection)
		data->ops->set_clock_selection(dev, false);

	return 0;
}

static int eqos_start_clks_rk(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;
	int tx_delay, rx_delay, ret;

	/*
	 * G68 适配（2026-12-13 实测）：本 BSP 的 RK3568 路径里没有任何
	 * clk_enable()，完全依赖 CRU 复位默认值。这颗板上 GMAC 的
	 * pclk/aclk/mac_clk_tx 没被打开，EQOS 的 DMA 软复位
	 * DMA_MODE.SWR 就永远清不掉，日志是 "EQOS_DMA_MODE_SWR stuck"，
	 * DHCP 因此每次都 "Could not start ethernet"。
	 * 这里按 DT 的 clock-names 把 GMAC 时钟逐个打开，并把
	 * stmmaceth / mac_clk_tx / clk_mac_speed 设到 125MHz（RGMII 千兆）。
	 * 顺带把每个时钟的实际频率打出来，方便对着串口日志核对。
	 */
	{
		static const char *const all_clks[] = {
			"stmmaceth", "mac_clk_rx", "mac_clk_tx",
			"clk_mac_refout", "aclk_mac", "pclk_mac",
			"clk_mac_speed", "ptp_ref",
		};
		struct clk c;
		int i;

		/*
		 * 只做“读一遍”的诊断，不再调 clk_set_rate：这棵树对 rk3568
		 * 只实现了 get_rate/set_rate/set_parent（没有 .enable），
		 * 而 SCLK_GMAC0_RX_TX 带 CLK_SET_RATE_PARENT，set_rate 会把
		 * CLKSEL_CON(31) 的 mux 改到 tx_div50/tx_div5，反而毁掉 TX 时钟。
		 * 时钟实际由 g68_gmac_clk_force() 直接压寄存器保证。
		 */
		for (i = 0; i < ARRAY_SIZE(all_clks); i++) {
			if (clk_get_by_name(dev, all_clks[i], &c))
				continue;
			printf("g68: clk %-14s rate %lu\n", all_clks[i],
			       (ulong)clk_get_rate(&c));
		}
	}

	if (dm_gpio_is_valid(&eqos->phy_reset_gpio)) {
		udelay(eqos->reset_delays[1]);

		ret = dm_gpio_set_value(&eqos->phy_reset_gpio, 0);
		if (ret < 0)
			return ret;

		udelay(eqos->reset_delays[2]);
	}

	if (data->integrated_phy && data->ops->integrated_phy_powerup)
		data->ops->integrated_phy_powerup(dev);

	if (data->ops->set_clock_selection)
		data->ops->set_clock_selection(dev, true);

	tx_delay = dev_read_u32_default(dev, "tx_delay", 0x30);
	rx_delay = dev_read_u32_default(dev, "rx_delay", 0x10);

	switch (pdata->phy_interface) {
	case PHY_INTERFACE_MODE_RGMII:
		return data->ops->set_to_rgmii(dev, tx_delay, rx_delay);
	case PHY_INTERFACE_MODE_RGMII_ID:
		return data->ops->set_to_rgmii(dev, 0, 0);
	case PHY_INTERFACE_MODE_RGMII_RXID:
		return data->ops->set_to_rgmii(dev, tx_delay, 0);
	case PHY_INTERFACE_MODE_RGMII_TXID:
		return data->ops->set_to_rgmii(dev, 0, rx_delay);
	case PHY_INTERFACE_MODE_RMII:
		return data->ops->set_to_rmii(dev);
	}

	return -EINVAL;
}

static int eqos_set_tx_clk_speed_rk(struct udevice *dev)
{
	struct eth_pdata *pdata = dev_get_plat(dev);
	struct rockchip_platform_data *data = pdata->priv_pdata;

	return data->ops->set_gmac_speed(dev);
}

static ulong eqos_get_tick_clk_rate_rk(struct udevice *dev)
{
	struct eqos_priv *eqos = dev_get_priv(dev);

	return clk_get_rate(&eqos->clk_master_bus);
}

static struct eqos_ops eqos_rockchip_ops = {
	.eqos_inval_desc = eqos_inval_desc_generic,
	.eqos_flush_desc = eqos_flush_desc_generic,
	.eqos_inval_buffer = eqos_inval_buffer_generic,
	.eqos_flush_buffer = eqos_flush_buffer_generic,
	.eqos_probe_resources = eqos_probe_resources_rk,
	.eqos_remove_resources = eqos_remove_resources_rk,
	.eqos_stop_resets = eqos_stop_resets_rk,
	.eqos_start_resets = eqos_start_resets_rk,
	.eqos_stop_clks = eqos_stop_clks_rk,
	.eqos_start_clks = eqos_start_clks_rk,
	.eqos_calibrate_pads = eqos_null_ops,
	.eqos_disable_calibration = eqos_null_ops,
	.eqos_set_tx_clk_speed = eqos_set_tx_clk_speed_rk,
	.eqos_get_enetaddr = eqos_null_ops,
	.eqos_get_tick_clk_rate = eqos_get_tick_clk_rate_rk,
};

struct eqos_config eqos_rockchip_config = {
	.reg_access_always_ok = false,
	.mdio_wait = 10,
	.swr_wait = 50,
	.config_mac = EQOS_MAC_RXQ_CTRL0_RXQ0EN_ENABLED_DCB,
	.config_mac_mdio = EQOS_MAC_MDIO_ADDRESS_CR_100_150,
	.axi_bus_width = EQOS_AXI_WIDTH_64,
	.interface = dev_read_phy_mode,
	.ops = &eqos_rockchip_ops,
};
