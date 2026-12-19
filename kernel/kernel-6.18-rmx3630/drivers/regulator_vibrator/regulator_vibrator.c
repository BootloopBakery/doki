// SPDX-License-Identifier: GPL-2.0
/*
 * Regulator-backed Vibrator LED-class driver (MT6358 VIBR LDO)
 * Ported cleanly to Linux 6.18 GKI DDK for realme 10 4G (RMX3630 / MT6789).
 *
 * Exposes native state/duration/activate sysfs attributes with hrtimer so
 * Android's vibrator HAL works cleanly without CONFIG_LEDS_TRIGGER_TRANSIENT.
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#define VIB_DEVICE "regulator_vibrator"
#define VIB_MAX_DURATION_MS 15000

struct reg_vibr {
	atomic_t reg_status;
	atomic_t vibr_state;
	atomic_t vibr_shutdown;
	struct mutex lock;
	struct hrtimer timer;
	unsigned int duration_ms;
	unsigned int state_cfg;
	struct workqueue_struct *vibr_queue;
	struct work_struct vibr_work;
	struct led_classdev vibr_cdev;
	struct regulator *reg;
	u32 min_volt;
	u32 max_volt;
	struct notifier_block oc_handle;
};

static void vibr_enable(struct reg_vibr *vibr)
{
	if (!atomic_read(&vibr->reg_status)) {
		if (!regulator_enable(vibr->reg))
			atomic_set(&vibr->reg_status, 1);
	}
}

static void vibr_disable(struct reg_vibr *vibr)
{
	if (atomic_read(&vibr->reg_status)) {
		if (!regulator_disable(vibr->reg))
			atomic_set(&vibr->reg_status, 0);
	}
}

static void update_vibrator(struct work_struct *work)
{
	struct reg_vibr *vibr = container_of(work, struct reg_vibr, vibr_work);

	if (atomic_read(&vibr->vibr_state))
		vibr_enable(vibr);
	else
		vibr_disable(vibr);
}

static enum hrtimer_restart vibr_timer_func(struct hrtimer *timer)
{
	struct reg_vibr *vibr = container_of(timer, struct reg_vibr, timer);

	atomic_set(&vibr->vibr_state, 0);
	queue_work(vibr->vibr_queue, &vibr->vibr_work);
	return HRTIMER_NORESTART;
}

static int regulator_vibrator_set(struct led_classdev *led_cdev,
				  enum led_brightness value)
{
	struct reg_vibr *vibr = container_of(led_cdev, struct reg_vibr, vibr_cdev);

	if (atomic_read(&vibr->vibr_shutdown) || value == LED_OFF) {
		hrtimer_cancel(&vibr->timer);
		atomic_set(&vibr->vibr_state, 0);
	} else {
		atomic_set(&vibr->vibr_state, 1);
	}

	queue_work(vibr->vibr_queue, &vibr->vibr_work);
	return 0;
}

/* Native transient-compatible sysfs attributes for Android vibrator HAL */
static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct reg_vibr *vibr = container_of(cdev, struct reg_vibr, vibr_cdev);

	return sysfs_emit(buf, "%u\n", vibr->state_cfg);
}

static ssize_t state_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct reg_vibr *vibr = container_of(cdev, struct reg_vibr, vibr_cdev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&vibr->lock);
	vibr->state_cfg = val ? 1 : 0;
	mutex_unlock(&vibr->lock);
	return count;
}
static DEVICE_ATTR_RW(state);

static ssize_t duration_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct reg_vibr *vibr = container_of(cdev, struct reg_vibr, vibr_cdev);

	return sysfs_emit(buf, "%u\n", vibr->duration_ms);
}

static ssize_t duration_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct reg_vibr *vibr = container_of(cdev, struct reg_vibr, vibr_cdev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	if (val > VIB_MAX_DURATION_MS)
		val = VIB_MAX_DURATION_MS;

	mutex_lock(&vibr->lock);
	vibr->duration_ms = val;
	mutex_unlock(&vibr->lock);
	return count;
}
static DEVICE_ATTR_RW(duration);

static ssize_t activate_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct reg_vibr *vibr = container_of(cdev, struct reg_vibr, vibr_cdev);

	return sysfs_emit(buf, "%d\n", atomic_read(&vibr->vibr_state));
}

static ssize_t activate_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct reg_vibr *vibr = container_of(cdev, struct reg_vibr, vibr_cdev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&vibr->lock);
	hrtimer_cancel(&vibr->timer);
	if (val && vibr->state_cfg && vibr->duration_ms > 0 &&
	    !atomic_read(&vibr->vibr_shutdown)) {
		atomic_set(&vibr->vibr_state, 1);
		queue_work(vibr->vibr_queue, &vibr->vibr_work);
		hrtimer_start(&vibr->timer, ms_to_ktime(vibr->duration_ms),
			      HRTIMER_MODE_REL);
	} else {
		atomic_set(&vibr->vibr_state, 0);
		queue_work(vibr->vibr_queue, &vibr->vibr_work);
	}
	mutex_unlock(&vibr->lock);
	return count;
}
static DEVICE_ATTR_RW(activate);

static struct attribute *vibr_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_duration.attr,
	&dev_attr_activate.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vibr);

static int regulator_oc_event(struct notifier_block *nb, unsigned long event,
			      void *data)
{
	struct reg_vibr *vibr = container_of(nb, struct reg_vibr, oc_handle);

	if (event == REGULATOR_EVENT_OVER_CURRENT ||
	    event == REGULATOR_EVENT_FAIL) {
		hrtimer_cancel(&vibr->timer);
		atomic_set(&vibr->vibr_state, 0);
		queue_work(vibr->vibr_queue, &vibr->vibr_work);
	}
	return NOTIFY_OK;
}

static int vib_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reg_vibr *vibr;
	const char *label = "vibrator";
	int ret;

	vibr = devm_kzalloc(dev, sizeof(*vibr), GFP_KERNEL);
	if (!vibr)
		return -ENOMEM;

	vibr->reg = devm_regulator_get(dev, "vib");
	if (IS_ERR(vibr->reg))
		return dev_err_probe(dev, PTR_ERR(vibr->reg),
				     "failed to get vib regulator\n");

	vibr->min_volt = 3000000;
	vibr->max_volt = 3000000;
	of_property_read_u32(dev->of_node, "min-volt", &vibr->min_volt);
	of_property_read_u32(dev->of_node, "max-volt", &vibr->max_volt);
	if (vibr->min_volt > vibr->max_volt)
		return -EINVAL;

	ret = regulator_set_voltage(vibr->reg, vibr->min_volt, vibr->max_volt);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to set vib voltage\n");

	vibr->vibr_queue = create_singlethread_workqueue(VIB_DEVICE);
	if (!vibr->vibr_queue)
		return -ENOMEM;

	mutex_init(&vibr->lock);
	INIT_WORK(&vibr->vibr_work, update_vibrator);
	hrtimer_setup(&vibr->timer, vibr_timer_func, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	vibr->state_cfg = 1;
	atomic_set(&vibr->vibr_shutdown, 0);
	atomic_set(&vibr->reg_status, regulator_is_enabled(vibr->reg) ? 1 : 0);

	of_property_read_string(dev->of_node, "label", &label);
	vibr->vibr_cdev.name = label;
	vibr->vibr_cdev.brightness_set_blocking = regulator_vibrator_set;
	vibr->vibr_cdev.groups = vibr_groups;

	ret = devm_led_classdev_register(dev, &vibr->vibr_cdev);
	if (ret < 0) {
		destroy_workqueue(vibr->vibr_queue);
		return ret;
	}

	ret = sysfs_create_group(&vibr->vibr_cdev.dev->kobj, &vibr_group);
	if (ret)
		dev_warn(dev, "failed to create vibrator sysfs group: %d\n", ret);

	vibr->oc_handle.notifier_call = regulator_oc_event;
	devm_regulator_register_notifier(vibr->reg, &vibr->oc_handle);

	platform_set_drvdata(pdev, vibr);
	dev_info(dev, "regulator vibrator ready (%u-%u uV, native state/duration/activate)\n",
		 vibr->min_volt, vibr->max_volt);
	return 0;
}

static void vib_remove(struct platform_device *pdev)
{
	struct reg_vibr *vibr = platform_get_drvdata(pdev);

	sysfs_remove_group(&vibr->vibr_cdev.dev->kobj, &vibr_group);
	hrtimer_cancel(&vibr->timer);
	cancel_work_sync(&vibr->vibr_work);
	vibr_disable(vibr);
	destroy_workqueue(vibr->vibr_queue);
}

static void vib_shutdown(struct platform_device *pdev)
{
	struct reg_vibr *vibr = platform_get_drvdata(pdev);

	atomic_set(&vibr->vibr_shutdown, 1);
	hrtimer_cancel(&vibr->timer);
	atomic_set(&vibr->vibr_state, 0);
	vibr_disable(vibr);
}

static int vib_suspend(struct device *dev)
{
	struct reg_vibr *vibr = dev_get_drvdata(dev);

	hrtimer_cancel(&vibr->timer);
	atomic_set(&vibr->vibr_state, 0);
	vibr_disable(vibr);
	return 0;
}

static const struct dev_pm_ops vib_pm_ops = {
	.suspend = vib_suspend,
};

static const struct of_device_id vib_of_match[] = {
	{ .compatible = "regulator-vibrator" },
	{ }
};
MODULE_DEVICE_TABLE(of, vib_of_match);

static struct platform_driver vib_driver = {
	.probe = vib_probe,
	.remove = vib_remove,
	.shutdown = vib_shutdown,
	.driver = {
		.name = VIB_DEVICE,
		.pm = &vib_pm_ops,
		.of_match_table = vib_of_match,
	},
};
module_platform_driver(vib_driver);

MODULE_DESCRIPTION("MT6358 Regulator Vibrator Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
