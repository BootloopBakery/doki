// SPDX-License-Identifier: GPL-2.0
/*
 * Awinic AW36518 I2C Camera Flash / Torch LED Driver
 * Clean Linux 6.18 GKI DDK driver (MTK flashlight-core + led_classdev)
 * for realme 10 4G (RMX3630 / MT6789).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>

#include "flashlight-core.h"

#define AW36518_REG_CHIP_ID		0x00
#define AW36518_REG_ENABLE		0x01
#define AW36518_REG_FLASH_BRT		0x03
#define AW36518_REG_TORCH_BRT		0x05
#define AW36518_REG_TIMING		0x08

#define AW36518_MODE_STANDBY		0x00
#define AW36518_MODE_TORCH		(0x08 | 0x03)
#define AW36518_MODE_FLASH		(0x0c | 0x03)

#define AW36518_LEVEL_NUM		26
#define AW36518_TORCH_MAX_LEVEL		6

static const u8 aw36518_torch_codes[AW36518_TORCH_MAX_LEVEL + 1] = {
	0x10, 0x20, 0x30, 0x45, 0x5a, 0x70, 0x85,
};

struct aw36518_dev {
	struct i2c_client *client;
	struct device *dev;
	struct mutex lock;
	struct pinctrl *pctrl;
	struct pinctrl_state *hwen_high;
	struct pinctrl_state *hwen_low;
	struct flashlight_device_id fl_id;
	struct led_classdev led_cdev;
	int level;
	bool enabled;
};

static struct aw36518_dev *g_aw36518;

static void aw36518_set_hwen(struct aw36518_dev *aw, bool high)
{
	if (!aw->pctrl)
		return;
	if (high && aw->hwen_high)
		pinctrl_select_state(aw->pctrl, aw->hwen_high);
	else if (!high && aw->hwen_low)
		pinctrl_select_state(aw->pctrl, aw->hwen_low);
}

static int aw36518_apply_locked(struct aw36518_dev *aw, bool on, int level)
{
	int ret;

	if (!on || level < 0) {
		i2c_smbus_write_byte_data(aw->client, AW36518_REG_ENABLE,
					  AW36518_MODE_STANDBY);
		aw36518_set_hwen(aw, false);
		aw->enabled = false;
		return 0;
	}

	aw36518_set_hwen(aw, true);
	usleep_range(1000, 1500);

	/* 600 ms hardware flash safety timeout */
	i2c_smbus_write_byte_data(aw->client, AW36518_REG_TIMING, 0x1a);

	if (level <= AW36518_TORCH_MAX_LEVEL) {
		u8 code = aw36518_torch_codes[level];

		ret = i2c_smbus_write_byte_data(aw->client, AW36518_REG_TORCH_BRT,
						code);
		if (!ret)
			ret = i2c_smbus_write_byte_data(aw->client,
							AW36518_REG_ENABLE,
							AW36518_MODE_TORCH);
	} else {
		u8 code = (u8)clamp_t(int, (level - AW36518_TORCH_MAX_LEVEL) * 12,
				      0x10, 0xbf);

		ret = i2c_smbus_write_byte_data(aw->client, AW36518_REG_FLASH_BRT,
						code);
		if (!ret)
			ret = i2c_smbus_write_byte_data(aw->client,
							AW36518_REG_ENABLE,
							AW36518_MODE_FLASH);
	}
	if (!ret)
		aw->enabled = true;
	return ret;
}

static int aw36518_fl_open(void) { return 0; }
static int aw36518_fl_release(void) { return 0; }

static int aw36518_fl_set_driver(int set)
{
	struct aw36518_dev *aw = g_aw36518;

	if (!aw)
		return -ENODEV;
	mutex_lock(&aw->lock);
	if (!set)
		aw36518_apply_locked(aw, false, 0);
	mutex_unlock(&aw->lock);
	return 0;
}

static ssize_t aw36518_fl_strobe_store(struct flashlight_arg arg)
{
	struct aw36518_dev *aw = g_aw36518;

	if (!aw)
		return -ENODEV;
	mutex_lock(&aw->lock);
	aw->level = clamp_t(int, arg.level, 0, AW36518_LEVEL_NUM - 1);
	aw36518_apply_locked(aw, arg.level > 0, aw->level);
	mutex_unlock(&aw->lock);
	return 0;
}

static int aw36518_fl_ioctl(unsigned int cmd, unsigned long arg)
{
	struct aw36518_dev *aw = g_aw36518;
	struct flashlight_dev_arg *fl_arg = (struct flashlight_dev_arg *)arg;
	int ret = 0;

	if (!aw || !fl_arg)
		return -EINVAL;

	mutex_lock(&aw->lock);
	switch (cmd) {
	case FLASH_IOC_SET_DUTY:
		aw->level = clamp_t(int, fl_arg->arg, 0, AW36518_LEVEL_NUM - 1);
		break;
	case FLASH_IOC_SET_ONOFF:
		ret = aw36518_apply_locked(aw, fl_arg->arg != 0, aw->level);
		break;
	case FLASH_IOC_GET_DUTY_NUMBER:
		fl_arg->arg = AW36518_LEVEL_NUM;
		break;
	case FLASH_IOC_GET_MAX_TORCH_DUTY:
		fl_arg->arg = AW36518_TORCH_MAX_LEVEL;
		break;
	case FLASH_IOC_GET_HW_TIMEOUT:
		fl_arg->arg = 600;
		break;
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&aw->lock);
	return ret;
}

static struct flashlight_operations aw36518_fl_ops = {
	.flashlight_open = aw36518_fl_open,
	.flashlight_release = aw36518_fl_release,
	.flashlight_ioctl = aw36518_fl_ioctl,
	.flashlight_strobe_store = aw36518_fl_strobe_store,
	.flashlight_set_driver = aw36518_fl_set_driver,
};

static int aw36518_led_set(struct led_classdev *cdev, enum led_brightness brt)
{
	struct aw36518_dev *aw = container_of(cdev, struct aw36518_dev, led_cdev);
	int level = brt ? clamp_t(int, (brt * AW36518_TORCH_MAX_LEVEL) / 255, 1,
				  AW36518_TORCH_MAX_LEVEL) : 0;

	mutex_lock(&aw->lock);
	aw36518_apply_locked(aw, brt > 0, level);
	mutex_unlock(&aw->lock);
	return 0;
}

static int aw36518_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct aw36518_dev *aw;
	int chip_id, ret;

	aw = devm_kzalloc(dev, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;

	aw->client = client;
	aw->dev = dev;
	mutex_init(&aw->lock);
	i2c_set_clientdata(client, aw);

	aw->pctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(aw->pctrl)) {
		aw->hwen_high = pinctrl_lookup_state(aw->pctrl, "hwen_high");
		aw->hwen_low = pinctrl_lookup_state(aw->pctrl, "hwen_low");
		if (IS_ERR(aw->hwen_high))
			aw->hwen_high = NULL;
		if (IS_ERR(aw->hwen_low))
			aw->hwen_low = NULL;
	} else {
		aw->pctrl = NULL;
	}

	aw36518_set_hwen(aw, true);
	usleep_range(1000, 1500);
	chip_id = i2c_smbus_read_byte_data(client, AW36518_REG_CHIP_ID);
	aw36518_set_hwen(aw, false);
	if (chip_id < 0)
		return dev_err_probe(dev, chip_id, "aw36518 i2c probe failed\n");

	aw->fl_id.type = 0;
	aw->fl_id.ct = 0;
	aw->fl_id.part = 0;
	strscpy(aw->fl_id.name, "aw36518", sizeof(aw->fl_id.name));
	aw->fl_id.channel = 0;
	aw->fl_id.decouple = 1;

	g_aw36518 = aw;
	ret = flashlight_dev_register_by_device_id(&aw->fl_id, &aw36518_fl_ops);
	if (ret < 0)
		dev_warn(dev, "flashlight_dev_register failed: %d\n", ret);

	aw->led_cdev.name = "flashlight";
	aw->led_cdev.max_brightness = 255;
	aw->led_cdev.brightness_set_blocking = aw36518_led_set;
	devm_led_classdev_register(dev, &aw->led_cdev);

	dev_info(dev, "AW36518 flashlight ready (chip_id=0x%02x)\n", chip_id & 0xff);
	return 0;
}

static void aw36518_remove(struct i2c_client *client)
{
	struct aw36518_dev *aw = i2c_get_clientdata(client);

	flashlight_dev_unregister_by_device_id(&aw->fl_id);
	mutex_lock(&aw->lock);
	aw36518_apply_locked(aw, false, 0);
	mutex_unlock(&aw->lock);
	if (g_aw36518 == aw)
		g_aw36518 = NULL;
}

static const struct of_device_id aw36518_of_match[] = {
	{ .compatible = "mediatek,flashlights_aw36518" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw36518_of_match);

static const struct i2c_device_id aw36518_id[] = {
	{ "aw36518", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw36518_id);

static struct i2c_driver aw36518_driver = {
	.probe = aw36518_probe,
	.remove = aw36518_remove,
	.id_table = aw36518_id,
	.driver = {
		.name = "aw36518_flashlight",
		.of_match_table = aw36518_of_match,
	},
};
module_i2c_driver(aw36518_driver);

MODULE_DESCRIPTION("AW36518 I2C Camera Flash/Torch Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
