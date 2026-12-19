// SPDX-License-Identifier: GPL-2.0
/*
 * FocalTech FT3518 I2C Capacitive Touchscreen driver (with 8x Hi-Res & DT2W)
 * Clean Linux 6.18 GKI DDK driver for realme 10 4G (RMX3630 / MT6789).
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/workqueue.h>

#include "mtk_disp_notify.h"

#define FTS_MAX_POINTS		10
#define FTS_REG_POINT_START	0x01
#define FTS_POINT_BUF_LEN	62 /* regs 0x01..0x3E */
#define FTS_REG_POWER_MODE	0xa5
#define FTS_POWER_SLEEP		0x03
#define FTS_REG_CHIP_ID_H	0xa3
#define FTS_REG_CHIP_ID_L	0x9f
#define FTS_REG_FW_VER		0xa6
#define FTS_REG_GESTURE_EN	0xd0
#define FTS_REG_GESTURE_MASK1	0xd1
#define FTS_REG_GESTURE_MASK2	0xd2
#define FTS_REG_GESTURE_DATA	0xd3
#define FTS_GESTURE_DOUBLE_TAP	0x24

#define FTS_MAX_X_HIRES		(1080 * 8 - 1) /* 8639 */
#define FTS_MAX_Y_HIRES		(2400 * 8 - 1) /* 19199 */

struct fts_ts_data {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *vdd_en_gpio;
	struct gpio_desc *reset_gpio;
	struct mutex lock;
	struct notifier_block disp_nb;
	struct work_struct resume_work;
	u32 max_x;
	u32 max_y;
	bool hires_x8;
	bool suspended;
	bool dt2w_enabled;
	bool irq_wake_enabled;
	bool irq_disabled;
};

static int fts_i2c_read(struct i2c_client *client, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret < 0)
		return ret;
	return ret == 2 ? 0 : -EIO;
}

static int fts_i2c_write_reg(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret;

	ret = i2c_master_send(client, buf, sizeof(buf));
	if (ret < 0)
		return ret;
	return ret == sizeof(buf) ? 0 : -EIO;
}

static void fts_hw_reset(struct fts_ts_data *ts, int delay_ms)
{
	if (!ts->reset_gpio)
		return;
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	if (delay_ms > 0)
		msleep(delay_ms);
}

static void fts_release_all_touches(struct fts_ts_data *ts)
{
	int slot;

	for (slot = 0; slot < FTS_MAX_POINTS; slot++) {
		input_mt_slot(ts->input, slot);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static void fts_handle_gesture(struct fts_ts_data *ts)
{
	u8 en = 0;
	u8 gbuf[26] = { 0 };

	if (fts_i2c_read(ts->client, FTS_REG_GESTURE_EN, &en, 1) || en != 1)
		return;
	if (fts_i2c_read(ts->client, FTS_REG_GESTURE_DATA, gbuf, sizeof(gbuf)))
		return;

	if (gbuf[0] == FTS_GESTURE_DOUBLE_TAP) {
		dev_info(&ts->client->dev, "ft3518: double-tap wakeup\n");
		pm_wakeup_event(&ts->client->dev, 500);
		input_report_key(ts->input, KEY_WAKEUP, 1);
		input_sync(ts->input);
		input_report_key(ts->input, KEY_WAKEUP, 0);
		input_sync(ts->input);
	}
}

static irqreturn_t fts_irq_handler(int irq, void *dev_id)
{
	struct fts_ts_data *ts = dev_id;
	u8 buf[FTS_POINT_BUF_LEN];
	u8 td_status;
	unsigned long active_mask = 0;
	int i, ret;

	mutex_lock(&ts->lock);

	if (ts->suspended) {
		if (ts->dt2w_enabled)
			fts_handle_gesture(ts);
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	ret = fts_i2c_read(ts->client, FTS_REG_POINT_START, buf, sizeof(buf));
	if (ret < 0) {
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	td_status = buf[1] & 0x0f;
	if (td_status > FTS_MAX_POINTS) {
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	for (i = 0; i < FTS_MAX_POINTS; i++) {
		int off = 2 + i * 6;
		u8 b0 = buf[off + 0];
		u8 b1 = buf[off + 1];
		u8 b2 = buf[off + 2];
		u8 b3 = buf[off + 3];
		u8 b4 = buf[off + 4];
		u8 b5 = buf[off + 5];
		u8 id, evt;
		u32 x, y;

		if (b2 > 0x9f)
			break;

		id = b2 >> 4;
		if (id >= FTS_MAX_POINTS)
			continue;

		evt = b0 >> 6;
		/* evt 0 = DOWN, 2 = CONTACT; 1 = UP, 3 = NO_EVENT */
		if (evt == 0 || evt == 2) {
			if (ts->hires_x8) {
				x = (((u32)(b0 & 0x0f) << 11) |
				     ((u32)b1 << 3) |
				     ((u32)(b4 >> 5) & 0x06) |
				     ((u32)(b0 >> 5) & 0x01));
				y = (((u32)(b2 & 0x0f) << 11) |
				     ((u32)b3 << 3) |
				     ((u32)(b4 >> 3) & 0x06) |
				     ((u32)(b0 >> 4) & 0x01));
			} else {
				x = ((u32)(b0 & 0x0f) << 8) | b1;
				y = ((u32)(b2 & 0x0f) << 8) | b3;
			}

			if (x > ts->max_x)
				x = ts->max_x;
			if (y > ts->max_y)
				y = ts->max_y;

			__set_bit(id, &active_mask);
			input_mt_slot(ts->input, id);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
			input_report_abs(ts->input, ABS_MT_POSITION_X, x);
			input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
			input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, b5 ? b5 : 1);
		}
	}

	for (i = 0; i < FTS_MAX_POINTS; i++) {
		if (!test_bit(i, &active_mask)) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

static void fts_suspend(struct fts_ts_data *ts)
{
	mutex_lock(&ts->lock);
	if (ts->suspended) {
		mutex_unlock(&ts->lock);
		return;
	}

	fts_release_all_touches(ts);
	if (ts->dt2w_enabled) {
		fts_i2c_write_reg(ts->client, FTS_REG_GESTURE_EN, 0x01);
		fts_i2c_write_reg(ts->client, FTS_REG_GESTURE_MASK1, 0x10);
		fts_i2c_write_reg(ts->client, FTS_REG_GESTURE_MASK2, 0x00);
		if (!ts->irq_wake_enabled && !enable_irq_wake(ts->client->irq))
			ts->irq_wake_enabled = true;
	} else {
		if (!ts->irq_disabled) {
			disable_irq(ts->client->irq);
			ts->irq_disabled = true;
		}
		fts_i2c_write_reg(ts->client, FTS_REG_POWER_MODE, FTS_POWER_SLEEP);
	}
	ts->suspended = true;
	mutex_unlock(&ts->lock);
}

static void fts_resume_work_fn(struct work_struct *work)
{
	struct fts_ts_data *ts = container_of(work, struct fts_ts_data, resume_work);

	mutex_lock(&ts->lock);
	if (!ts->suspended) {
		mutex_unlock(&ts->lock);
		return;
	}

	if (ts->irq_wake_enabled) {
		disable_irq_wake(ts->client->irq);
		ts->irq_wake_enabled = false;
	}

	fts_hw_reset(ts, 120);
	fts_i2c_write_reg(ts->client, FTS_REG_GESTURE_EN, 0x00);
	fts_release_all_touches(ts);
	if (ts->irq_disabled) {
		enable_irq(ts->client->irq);
		ts->irq_disabled = false;
	}
	ts->suspended = false;
	mutex_unlock(&ts->lock);
}

static int fts_disp_notifier_cb(struct notifier_block *nb, unsigned long event,
				void *data)
{
	struct fts_ts_data *ts = container_of(nb, struct fts_ts_data, disp_nb);
	int *blank = data;

	if (!blank)
		return NOTIFY_DONE;

	if (event == MTK_DISP_EARLY_EVENT_BLANK &&
	    *blank == MTK_DISP_BLANK_POWERDOWN) {
		cancel_work_sync(&ts->resume_work);
		fts_suspend(ts);
		return NOTIFY_OK;
	}

	if (event == MTK_DISP_EVENT_BLANK &&
	    *blank == MTK_DISP_BLANK_UNBLANK) {
		schedule_work(&ts->resume_work);
		return NOTIFY_OK;
	}

	return NOTIFY_DONE;
}

static ssize_t dt2w_enable_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct fts_ts_data *ts = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", ts->dt2w_enabled ? 1 : 0);
}

static ssize_t dt2w_enable_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct fts_ts_data *ts = dev_get_drvdata(dev);
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	mutex_lock(&ts->lock);
	ts->dt2w_enabled = val;
	mutex_unlock(&ts->lock);
	return count;
}
static DEVICE_ATTR_RW(dt2w_enable);

static int fts_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct fts_ts_data *ts;
	u8 id_h = 0, id_l = 0, fw_ver = 0;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->resume_work, fts_resume_work_fn);
	i2c_set_clientdata(client, ts);

	ts->hires_x8 = of_property_read_bool(dev->of_node, "focaltech,hires-x8");
	ts->max_x = ts->hires_x8 ? FTS_MAX_X_HIRES : 1079;
	ts->max_y = ts->hires_x8 ? FTS_MAX_Y_HIRES : 2399;
	of_property_read_u32(dev->of_node, "touchscreen-size-x", &ts->max_x);
	of_property_read_u32(dev->of_node, "touchscreen-size-y", &ts->max_y);

	ts->vdd_en_gpio = devm_gpiod_get_optional(dev, "vdd-en", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->vdd_en_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->vdd_en_gpio),
				     "failed to get vdd-en-gpios\n");
	if (ts->vdd_en_gpio) {
		gpiod_set_value_cansleep(ts->vdd_en_gpio, 1);
		msleep(5);
	}

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "failed to get reset-gpios\n");

	fts_hw_reset(ts, 150);

	ret = fts_i2c_read(client, FTS_REG_CHIP_ID_H, &id_h, 1);
	if (ret < 0)
		return dev_err_probe(dev, ret, "ft3518 i2c probe read failed\n");
	fts_i2c_read(client, FTS_REG_CHIP_ID_L, &id_l, 1);
	fts_i2c_read(client, FTS_REG_FW_VER, &fw_ver, 1);
	dev_info(dev, "FocalTech FT3518 detected: id=0x%02x%02x fw=0x%02x (%ux%u hires=%d)\n",
		 id_h, id_l, fw_ver, ts->max_x + 1, ts->max_y + 1, ts->hires_x8);

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "touchpanel";
	ts->input->id.bustype = BUS_I2C;
	ts->input->dev.parent = dev;

	__set_bit(EV_ABS, ts->input->evbit);
	__set_bit(EV_KEY, ts->input->evbit);
	__set_bit(BTN_TOUCH, ts->input->keybit);
	__set_bit(KEY_WAKEUP, ts->input->keybit);
	__set_bit(INPUT_PROP_DIRECT, ts->input->propbit);

	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, ts->max_x, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, ts->max_y, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	ret = input_mt_init_slots(ts->input, FTS_MAX_POINTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, fts_irq_handler,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					"focaltech_ft3518", ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request touch irq %d\n",
				     client->irq);

	device_init_wakeup(dev, true);
	device_create_file(dev, &dev_attr_dt2w_enable);

	ts->disp_nb.notifier_call = fts_disp_notifier_cb;
	mtk_disp_notifier_register("focaltech_ft3518", &ts->disp_nb);
	return 0;
}

static void fts_remove(struct i2c_client *client)
{
	struct fts_ts_data *ts = i2c_get_clientdata(client);

	mtk_disp_notifier_unregister(&ts->disp_nb);
	cancel_work_sync(&ts->resume_work);
	device_remove_file(&client->dev, &dev_attr_dt2w_enable);
}

static const struct of_device_id fts_of_match[] = {
	{ .compatible = "focaltech,ft3518-rmx3630" },
	{ .compatible = "focaltech,fts" },
	{ }
};
MODULE_DEVICE_TABLE(of, fts_of_match);

static const struct i2c_device_id fts_id[] = {
	{ "focaltech_ft3518", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fts_id);

static struct i2c_driver fts_driver = {
	.probe = fts_probe,
	.remove = fts_remove,
	.id_table = fts_id,
	.driver = {
		.name = "focaltech_ft3518",
		.of_match_table = fts_of_match,
	},
};
module_i2c_driver(fts_driver);

MODULE_DESCRIPTION("FocalTech FT3518 I2C Touchscreen Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
