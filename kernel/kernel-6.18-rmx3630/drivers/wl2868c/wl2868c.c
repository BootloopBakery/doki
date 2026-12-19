// SPDX-License-Identifier: GPL-2.0
/*
 * WL2868C / ET5907 / FAN53870 7-channel LDO PMIC driver
 * Ported to Linux 6.18 GKI DDK for realme 10 4G (RMX3630 / MT6789).
 *
 * Supplies AMOLED panel VCI (LDO3 = 3000 mV, boot-on by LK),
 * Goodix fingerprint LDO, and camera sensor rails.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>

#include "wl2868c.h"

enum wl2868c_gpio_state {
	WL2868C_GPIO_STATE_RST0,
	WL2868C_GPIO_STATE_RST1,
	WL2868C_GPIO_EXT_BUCK_EN0,
	WL2868C_GPIO_EXT_BUCK_EN1,
	WL2836D18_GPIO_STATE_RST0,
	WL2836D18_GPIO_STATE_RST1,
	WL2868C_GPIO_STATE_MAX
};

struct wl2868c_chip_info {
	u16 i2c_addr;
	u16 chip_addr;
	u16 chip_id;
	u16 enable_addr;
};

static const struct wl2868c_chip_info wl2868c_chips[] = {
	{ WL2868C_LDO_I2C_ADDR, WL2868C_CHIP_REV_ADDR, CAMERA_LDO_WL2868C, WL2868C_LDO_EN_ADDR },
	{ ET5907_LDO_I2C_ADDR, ET5907_CHIP_REV_ADDR, CAMERA_LDO_ET5907, ET5907_LDO_EN_ADDR },
	{ FAN53870_LDO_I2C_ADDR, FAN53870_CHIP_REV_ADDR, CAMERA_LDO_FAN53870, FAN53870_LDO_EN_ADDR },
};

static const char *const wl2868c_state_name[WL2868C_GPIO_STATE_MAX] = {
	"wl2868c_gpio_rst0",
	"wl2868c_gpio_rst1",
	"wl2868c_gpio_ext_buck_en0",
	"wl2868c_gpio_ext_buck_en1",
	"wl2836d18_gpio_en0",
	"wl2836d18_gpio_en1",
};

static DEFINE_MUTEX(wl2868c_mutex);
static int wl2868c_chip_idx;
/* LDO refcounts start at 0 since panel cold-inits via lcm_prepare() */
static int wl2868c_refcnt[LDO_MAX];
static struct i2c_client *wl2868c_client;
static struct pinctrl *wl2868c_pctrl;

static int wl2868c_write_reg(u8 reg, u8 val)
{
	if (!wl2868c_client)
		return -ENODEV;
	return i2c_smbus_write_byte_data(wl2868c_client, reg, val);
}

static int wl2868c_read_reg(u8 reg)
{
	if (!wl2868c_client)
		return -ENODEV;
	return i2c_smbus_read_byte_data(wl2868c_client, reg);
}

static int wl2868c_select_pinctrl(enum wl2868c_gpio_state state)
{
	struct pinctrl_state *ps;

	if (!wl2868c_pctrl || state >= WL2868C_GPIO_STATE_MAX)
		return -ENODEV;

	ps = pinctrl_lookup_state(wl2868c_pctrl, wl2868c_state_name[state]);
	if (IS_ERR(ps)) {
		pr_err("wl2868c: pinctrl lookup '%s' failed: %ld\n",
		       wl2868c_state_name[state], PTR_ERR(ps));
		return PTR_ERR(ps);
	}
	return pinctrl_select_state(wl2868c_pctrl, ps);
}

static void wl2868c_set_ext_buck_en(enum wl2868c_select ldonum, bool en)
{
	if (ldonum != LDO1 && ldonum != LDO2)
		return;
	if (!en && (wl2868c_refcnt[LDO1] > 0 || wl2868c_refcnt[LDO2] > 0))
		return;
	wl2868c_select_pinctrl(en ? WL2868C_GPIO_EXT_BUCK_EN1
				  : WL2868C_GPIO_EXT_BUCK_EN0);
}

static int wl2868c_set_ldo_en_locked(enum wl2868c_select ldonum, bool en)
{
	const struct wl2868c_chip_info *chip = &wl2868c_chips[wl2868c_chip_idx];
	int ret;
	u8 val;

	if (ldonum < LDO1 || ldonum >= LDO8)
		return -EINVAL;

	ret = wl2868c_read_reg(chip->enable_addr);
	if (ret < 0)
		return ret;

	if (!en) {
		val = ret & ~(1u << ldonum);
	} else {
		val = ret | (1u << ldonum);
		if (chip->chip_id == CAMERA_LDO_WL2868C)
			val |= 0x80;
	}

	return wl2868c_write_reg(chip->enable_addr, val);
}

static int wl2868c_set_ldo_mv_locked(enum wl2868c_select ldonum, u32 mv)
{
	const struct wl2868c_chip_info *chip = &wl2868c_chips[wl2868c_chip_idx];
	u32 code;
	u8 reg;

	if (ldonum < LDO1 || ldonum >= LDO8)
		return -EINVAL;

	if (ldonum == LDO1 || ldonum == LDO2) {
		if (chip->chip_id == CAMERA_LDO_WL2868C) {
			if (mv < 496)
				return -EINVAL;
			code = (mv - 496) / 8;
		} else if (chip->chip_id == CAMERA_LDO_FAN53870) {
			if (mv < 800)
				return -EINVAL;
			code = (mv - 800) / 8 + 99;
		} else {
			if (mv < 600)
				return -EINVAL;
			code = (mv - 600) / 6;
		}
	} else {
		if (chip->chip_id == CAMERA_LDO_WL2868C) {
			if (mv < 1504)
				return -EINVAL;
			code = (mv - 1504) / 8;
		} else if (chip->chip_id == CAMERA_LDO_FAN53870) {
			if (mv < 1500)
				return -EINVAL;
			code = (mv - 1500) / 8 + 16;
		} else {
			if (mv < 1200)
				return -EINVAL;
			code = (mv - 1200) / 10;
		}
	}

	reg = ldonum + (chip->chip_id == CAMERA_LDO_WL2868C
			? WL2868C_LDO1_OUT_ADDR : LDO1_OUT_ADDR);
	return wl2868c_write_reg(reg, (u8)code);
}

int wl2868c_set_ldo_enable(enum wl2868c_select ldonum, u32 voltage_mv)
{
	int ret = 0;

	if (ldonum < LDO1 || ldonum >= LDO_MAX)
		return -EINVAL;

	mutex_lock(&wl2868c_mutex);
	wl2868c_refcnt[ldonum]++;
	if (wl2868c_refcnt[ldonum] == 1) {
		if (ldonum == LDO8) {
			ret = wl2868c_select_pinctrl(WL2836D18_GPIO_STATE_RST1);
		} else {
			wl2868c_set_ext_buck_en(ldonum, true);
			ret = wl2868c_set_ldo_mv_locked(ldonum, voltage_mv);
			if (!ret)
				ret = wl2868c_set_ldo_en_locked(ldonum, true);
		}
		if (ret < 0)
			wl2868c_refcnt[ldonum]--;
	}
	mutex_unlock(&wl2868c_mutex);
	return ret;
}
EXPORT_SYMBOL(wl2868c_set_ldo_enable);

int wl2868c_set_ldo_disable(enum wl2868c_select ldonum)
{
	int ret = 0;

	if (ldonum < LDO1 || ldonum >= LDO_MAX)
		return -EINVAL;

	mutex_lock(&wl2868c_mutex);
	if (wl2868c_refcnt[ldonum] <= 0) {
		mutex_unlock(&wl2868c_mutex);
		return 0;
	}
	wl2868c_refcnt[ldonum]--;
	if (wl2868c_refcnt[ldonum] == 0) {
		if (ldonum == LDO8) {
			ret = wl2868c_select_pinctrl(WL2836D18_GPIO_STATE_RST0);
		} else {
			ret = wl2868c_set_ldo_en_locked(ldonum, false);
			wl2868c_set_ext_buck_en(ldonum, false);
		}
	}
	mutex_unlock(&wl2868c_mutex);
	return ret;
}
EXPORT_SYMBOL(wl2868c_set_ldo_disable);

int fingerprint_ldo_enable(unsigned int ldo_num, unsigned int mv)
{
	if (ldo_num < 1 || ldo_num > 7)
		return -EINVAL;
	return wl2868c_set_ldo_enable((enum wl2868c_select)(ldo_num - 1), mv);
}
EXPORT_SYMBOL(fingerprint_ldo_enable);

int fingerprint_ldo_disable(unsigned int ldo_num, unsigned int mv)
{
	if (ldo_num < 1 || ldo_num > 7)
		return -EINVAL;
	return wl2868c_set_ldo_disable((enum wl2868c_select)(ldo_num - 1));
}
EXPORT_SYMBOL(fingerprint_ldo_disable);

static int wl2868c_gpio_probe(struct platform_device *pdev)
{
	struct pinctrl *pctrl;

	pctrl = devm_pinctrl_get(&pdev->dev);
	if (IS_ERR(pctrl))
		return dev_err_probe(&pdev->dev, PTR_ERR(pctrl),
				     "failed to get wl2868c pinctrl\n");

	wl2868c_pctrl = pctrl;
	dev_info(&pdev->dev, "wl2868c gpio pinctrl ready\n");
	return 0;
}

static void wl2868c_gpio_remove(struct platform_device *pdev)
{
	wl2868c_pctrl = NULL;
}

static const struct of_device_id wl2868c_gpio_of_match[] = {
	{ .compatible = "mediatek,gpio_wl2868c" },
	{ }
};
MODULE_DEVICE_TABLE(of, wl2868c_gpio_of_match);

static struct platform_driver wl2868c_platform_driver = {
	.probe = wl2868c_gpio_probe,
	.remove = wl2868c_gpio_remove,
	.driver = {
		.name = "wl2868c_gpio",
		.of_match_table = wl2868c_gpio_of_match,
	},
};

static int wl2868c_i2c_probe(struct i2c_client *client)
{
	int i, chipid;

	if (!wl2868c_pctrl)
		return -EPROBE_DEFER;

	wl2868c_select_pinctrl(WL2868C_GPIO_STATE_RST1);
	usleep_range(1000, 1500);

	mutex_lock(&wl2868c_mutex);
	for (i = 0; i < ARRAY_SIZE(wl2868c_chips); i++) {
		client->addr = wl2868c_chips[i].i2c_addr;
		wl2868c_client = client;
		chipid = wl2868c_read_reg(wl2868c_chips[i].chip_addr);
		if (chipid >= 0 && (chipid & 0xff) == wl2868c_chips[i].chip_id) {
			wl2868c_chip_idx = i;
			dev_info(&client->dev,
				 "detected LDO PMIC idx=%d addr=0x%02x id=0x%02x\n",
				 i, client->addr, chipid & 0xff);
			mutex_unlock(&wl2868c_mutex);
			return 0;
		}
	}
	wl2868c_client = NULL;
	mutex_unlock(&wl2868c_mutex);

	dev_warn(&client->dev, "no wl2868c/et5907/fan53870 responded on i2c\n");
	return -ENODEV;
}

static void wl2868c_i2c_remove(struct i2c_client *client)
{
	mutex_lock(&wl2868c_mutex);
	if (wl2868c_client == client)
		wl2868c_client = NULL;
	mutex_unlock(&wl2868c_mutex);
}

static const struct of_device_id wl2868c_i2c_of_match[] = {
	{ .compatible = "mediatek,i2c_wl2868c" },
	{ }
};
MODULE_DEVICE_TABLE(of, wl2868c_i2c_of_match);

static const struct i2c_device_id wl2868c_i2c_id[] = {
	{ "WL2868C_I2C", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, wl2868c_i2c_id);

static struct i2c_driver wl2868c_i2c_driver = {
	.probe = wl2868c_i2c_probe,
	.remove = wl2868c_i2c_remove,
	.id_table = wl2868c_i2c_id,
	.driver = {
		.name = "wl2868c_i2c",
		.of_match_table = wl2868c_i2c_of_match,
	},
};

static int __init wl2868c_init(void)
{
	int ret;

	ret = platform_driver_register(&wl2868c_platform_driver);
	if (ret)
		return ret;
	ret = i2c_add_driver(&wl2868c_i2c_driver);
	if (ret) {
		platform_driver_unregister(&wl2868c_platform_driver);
		return ret;
	}
	return 0;
}

static void __exit wl2868c_exit(void)
{
	i2c_del_driver(&wl2868c_i2c_driver);
	platform_driver_unregister(&wl2868c_platform_driver);
}

module_init(wl2868c_init);
module_exit(wl2868c_exit);

MODULE_DESCRIPTION("WL2868C 7-ch LDO PMIC driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
