// SPDX-License-Identifier: GPL-2.0
/*
 * Si-In SIA8100X Single-Wire OWI Pulse-Mode Class-K Speaker PA Driver
 * Clean Linux 6.18 GKI DDK driver for realme 10 4G (RMX3630 / MT6789).
 *
 * Drives GPIO 52 (si,si_pa_reset) with exact OWI mode pulse count (default 9)
 * under an IRQ-disabled spinlock to keep pulse width accurate (~5 us).
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#include "sia81xx_pa.h"

#define SIA81XX_OWI_PULSE_US	5
#define SIA81XX_OWI_OFF_MS	3
#define SIA81XX_OWI_LATCH_MS	2

struct sia81xx_pa {
	struct device *dev;
	struct gpio_desc *en_gpio;
	struct mutex lock;
	raw_spinlock_t pulse_lock;
	u32 owi_mode;
	bool enabled;
};

static struct sia81xx_pa *g_sia81xx;

static void sia81xx_send_owi_pulses(struct sia81xx_pa *pa, u32 pulses)
{
	unsigned long flags;
	u32 i;

	if (!pa->en_gpio || pulses == 0)
		return;

	/* Start from clean low state */
	gpiod_set_value(pa->en_gpio, 0);
	udelay(200);

	raw_spin_lock_irqsave(&pa->pulse_lock, flags);
	for (i = 0; i < pulses; i++) {
		gpiod_set_value(pa->en_gpio, 1);
		udelay(SIA81XX_OWI_PULSE_US);
		if (i + 1 < pulses) {
			gpiod_set_value(pa->en_gpio, 0);
			udelay(SIA81XX_OWI_PULSE_US);
		}
	}
	raw_spin_unlock_irqrestore(&pa->pulse_lock, flags);

	/* Keep HIGH > 1.5 ms to latch the selected OWI gain/boost mode */
	msleep(SIA81XX_OWI_LATCH_MS);
}

int sia81xx_spk_set(bool on)
{
	struct sia81xx_pa *pa = g_sia81xx;

	if (!pa || !pa->en_gpio)
		return -ENODEV;

	mutex_lock(&pa->lock);
	if (on) {
		if (!pa->enabled) {
			sia81xx_send_owi_pulses(pa, pa->owi_mode);
			pa->enabled = true;
		}
	} else {
		if (pa->enabled) {
			gpiod_set_value(pa->en_gpio, 0);
			msleep(SIA81XX_OWI_OFF_MS);
			pa->enabled = false;
		}
	}
	mutex_unlock(&pa->lock);
	return 0;
}
EXPORT_SYMBOL(sia81xx_spk_set);

static ssize_t spk_enable_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct sia81xx_pa *pa = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", pa->enabled ? 1 : 0);
}

static ssize_t spk_enable_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	bool on;

	if (kstrtobool(buf, &on))
		return -EINVAL;
	sia81xx_spk_set(on);
	return count;
}
static DEVICE_ATTR_RW(spk_enable);

static int sia81xx_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sia81xx_pa *pa;

	pa = devm_kzalloc(dev, sizeof(*pa), GFP_KERNEL);
	if (!pa)
		return -ENOMEM;

	pa->dev = dev;
	mutex_init(&pa->lock);
	raw_spin_lock_init(&pa->pulse_lock);

	pa->owi_mode = 9;
	of_property_read_u32(dev->of_node, "owi_mode", &pa->owi_mode);
	if (pa->owi_mode < 1 || pa->owi_mode > 16)
		pa->owi_mode = 9;

	pa->en_gpio = devm_gpiod_get(dev, "si,si_pa_reset", GPIOD_OUT_LOW);
	if (IS_ERR(pa->en_gpio))
		pa->en_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(pa->en_gpio))
		return dev_err_probe(dev, PTR_ERR(pa->en_gpio),
				     "failed to get sia81xx enable gpio\n");

	gpiod_set_value(pa->en_gpio, 0);
	platform_set_drvdata(pdev, pa);
	g_sia81xx = pa;

	device_create_file(dev, &dev_attr_spk_enable);
	dev_info(dev, "SIA81xx speaker PA ready (owi_mode=%u)\n", pa->owi_mode);
	return 0;
}

static void sia81xx_remove(struct platform_device *pdev)
{
	struct sia81xx_pa *pa = platform_get_drvdata(pdev);

	device_remove_file(&pdev->dev, &dev_attr_spk_enable);
	sia81xx_spk_set(false);
	if (g_sia81xx == pa)
		g_sia81xx = NULL;
}

static const struct of_device_id sia81xx_of_match[] = {
	{ .compatible = "si,sia81xx" },
	{ }
};
MODULE_DEVICE_TABLE(of, sia81xx_of_match);

static struct platform_driver sia81xx_driver = {
	.probe = sia81xx_probe,
	.remove = sia81xx_remove,
	.driver = {
		.name = "sia81xx_pa",
		.of_match_table = sia81xx_of_match,
	},
};
module_platform_driver(sia81xx_driver);

MODULE_DESCRIPTION("SIA8100X Single-Wire OWI Speaker PA Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
