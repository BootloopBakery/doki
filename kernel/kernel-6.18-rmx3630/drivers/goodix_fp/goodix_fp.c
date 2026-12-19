// SPDX-License-Identifier: GPL-2.0
/*
 * Goodix G_3956 TEE Fingerprint Driver (/dev/goodix_fp)
 * Clean Linux 6.18 GKI DDK driver for realme 10 4G (RMX3630 / MT6789).
 *
 * Implements the exact char-device ioctl ('O') + Netlink (proto 25) ABI
 * expected by the vendor Goodix HIDL 2.3 HAL, using wl2868c LDO4 (3.0V),
 * GPIO 108 reset, GPIO 19 IRQ, SPI3 clocks, and mtk_disp_notifier.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <net/sock.h>

#include "mtk_disp_notify.h"
#include "wl2868c.h"

#define FP_DEV_NAME			"goodix_fp"
#define FP_NETLINK_PROTO		25

#define FP_NET_EVENT_IRQ		1
#define FP_NET_EVENT_FB_BLACK		2
#define FP_NET_EVENT_FB_UNBLACK		3

#define FP_IOC_MAGIC			'g'
#define FP_IOC_INIT			_IOR(FP_IOC_MAGIC, 0, u8)
#define FP_IOC_EXIT			_IO(FP_IOC_MAGIC, 1)
#define FP_IOC_RESET			_IO(FP_IOC_MAGIC, 2)
#define FP_IOC_ENABLE_IRQ		_IO(FP_IOC_MAGIC, 3)
#define FP_IOC_DISABLE_IRQ		_IO(FP_IOC_MAGIC, 4)
#define FP_IOC_ENABLE_SPI_CLK		_IOW(FP_IOC_MAGIC, 5, u32)
#define FP_IOC_DISABLE_SPI_CLK		_IO(FP_IOC_MAGIC, 6)
#define FP_IOC_ENABLE_POWER		_IO(FP_IOC_MAGIC, 7)
#define FP_IOC_DISABLE_POWER		_IO(FP_IOC_MAGIC, 8)
#define FP_IOC_ENTER_SLEEP_MODE		_IO(FP_IOC_MAGIC, 10)
#define FP_IOC_GET_FW_INFO		_IOR(FP_IOC_MAGIC, 11, u8)
#define FP_IOC_REMOVE			_IO(FP_IOC_MAGIC, 12)
#define FP_IOC_RD_IRQ_VALUE		_IOW(FP_IOC_MAGIC, 13, u32)
#define FP_IOC_POWER_RESET		_IO(FP_IOC_MAGIC, 17)
#define FP_IOC_WAKELOCK_ENABLE		_IO(FP_IOC_MAGIC, 18)
#define FP_IOC_WAKELOCK_DISABLE		_IO(FP_IOC_MAGIC, 19)
#define FP_IOC_RESET_GPIO_LOW		_IO(FP_IOC_MAGIC, 25)
#define FP_IOC_RESET_GPIO_HIGH		_IO(FP_IOC_MAGIC, 26)
#define FP_IOC_NETLINK_INIT		_IO(FP_IOC_MAGIC, 29)
#define FP_IOC_RD_NETLINK_VALUE		_IO(FP_IOC_MAGIC, 30)

struct goodix_fp_dev {
	struct device *dev;
	struct miscdevice miscdev;
	struct mutex lock;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct pinctrl *pctrl;
	struct pinctrl_state *cs_func;
	struct clk *spi_parent_clk;
	struct clk *spi_sel_clk;
	struct clk *spi_clk;
	struct sock *nl_sk;
	struct notifier_block disp_nb;
	struct wakeup_source *ws;
	struct proc_dir_entry *fp_id_proc;

	int irq;
	u32 ldo_num;
	u32 ldo_mv;
	u32 hal_pid;
	bool irq_enabled;
	bool power_on;
	bool spi_clk_on;
};

static struct goodix_fp_dev *g_fp;

static int goodix_fp_id_show(struct seq_file *m, void *v)
{
	seq_puts(m, "G_3956");
	return 0;
}

static void fp_send_netlink(struct goodix_fp_dev *fp, u8 msg)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;

	if (!fp->nl_sk || fp->hal_pid == 0)
		return;

	skb = nlmsg_new(1, GFP_ATOMIC);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, NLMSG_DONE, 1, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}
	*(u8 *)nlmsg_data(nlh) = msg;
	NETLINK_CB(skb).dst_group = 0;
	netlink_unicast(fp->nl_sk, skb, fp->hal_pid, MSG_DONTWAIT);
}

static void fp_nl_recv(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;

	if (!g_fp || skb->len < nlmsg_total_size(0))
		return;
	nlh = nlmsg_hdr(skb);
	g_fp->hal_pid = nlh->nlmsg_pid;
}

static int fp_netlink_init(struct goodix_fp_dev *fp)
{
	struct netlink_kernel_cfg cfg = {
		.input = fp_nl_recv,
	};

	if (fp->nl_sk)
		return 0;

	fp->nl_sk = netlink_kernel_create(&init_net, FP_NETLINK_PROTO, &cfg);
	return fp->nl_sk ? 0 : -ENOMEM;
}

static void fp_power_set(struct goodix_fp_dev *fp, bool on)
{
	if (on == fp->power_on)
		return;

	if (on) {
		if (fp->ldo_num >= 1 && fp->ldo_num <= 7)
			fingerprint_ldo_enable(fp->ldo_num, fp->ldo_mv);
		usleep_range(5000, 6000);
		if (fp->cs_func && fp->pctrl)
			pinctrl_select_state(fp->pctrl, fp->cs_func);
		fp->power_on = true;
	} else {
		if (fp->reset_gpio)
			gpiod_set_value_cansleep(fp->reset_gpio, 0);
		usleep_range(2000, 3000);
		if (fp->ldo_num >= 1 && fp->ldo_num <= 7)
			fingerprint_ldo_disable(fp->ldo_num, fp->ldo_mv);
		fp->power_on = false;
	}
}

static void fp_hw_reset(struct goodix_fp_dev *fp, u32 delay_ms)
{
	if (!fp->reset_gpio)
		return;
	gpiod_set_value_cansleep(fp->reset_gpio, 0);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(fp->reset_gpio, 1);
	if (delay_ms)
		msleep(delay_ms);
}

static void fp_spi_clk_set(struct goodix_fp_dev *fp, bool on)
{
	if (on == fp->spi_clk_on)
		return;

	if (on) {
		if (fp->spi_parent_clk && fp->spi_sel_clk)
			clk_set_parent(fp->spi_sel_clk, fp->spi_parent_clk);
		clk_prepare_enable(fp->spi_sel_clk);
		clk_prepare_enable(fp->spi_clk);
		fp->spi_clk_on = true;
	} else {
		clk_disable_unprepare(fp->spi_clk);
		clk_disable_unprepare(fp->spi_sel_clk);
		fp->spi_clk_on = false;
	}
}

static irqreturn_t fp_irq_handler(int irq, void *data)
{
	struct goodix_fp_dev *fp = data;

	if (fp->ws)
		pm_wakeup_ws_event(fp->ws, 1000, false);
	fp_send_netlink(fp, FP_NET_EVENT_IRQ);
	return IRQ_HANDLED;
}

static int fp_disp_notifier_cb(struct notifier_block *nb, unsigned long event,
			       void *data)
{
	struct goodix_fp_dev *fp = container_of(nb, struct goodix_fp_dev, disp_nb);
	int *blank = data;

	if (!blank || event != MTK_DISP_EVENT_BLANK)
		return NOTIFY_DONE;

	if (*blank == MTK_DISP_BLANK_POWERDOWN)
		fp_send_netlink(fp, FP_NET_EVENT_FB_BLACK);
	else if (*blank == MTK_DISP_BLANK_UNBLANK)
		fp_send_netlink(fp, FP_NET_EVENT_FB_UNBLACK);

	return NOTIFY_OK;
}

static long fp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct goodix_fp_dev *fp = g_fp;
	u8 val8 = 0;
	u32 val32 = 0;
	int ret = 0;

	if (!fp || _IOC_TYPE(cmd) != FP_IOC_MAGIC)
		return -ENOTTY;

	mutex_lock(&fp->lock);
	switch (cmd) {
	case FP_IOC_INIT:
		fp_netlink_init(fp);
		val8 = FP_NETLINK_PROTO;
		if (copy_to_user((void __user *)arg, &val8, sizeof(val8)))
			ret = -EFAULT;
		break;
	case FP_IOC_NETLINK_INIT:
		ret = fp_netlink_init(fp);
		break;
	case FP_IOC_RD_NETLINK_VALUE:
		val32 = FP_NETLINK_PROTO;
		if (copy_to_user((void __user *)arg, &val32, sizeof(val32)))
			ret = -EFAULT;
		break;
	case FP_IOC_EXIT:
	case FP_IOC_REMOVE:
		if (fp->irq_enabled && fp->irq > 0) {
			disable_irq_nosync(fp->irq);
			fp->irq_enabled = false;
		}
		break;
	case FP_IOC_RESET:
		fp_hw_reset(fp, 3);
		break;
	case FP_IOC_POWER_RESET:
		fp_power_set(fp, false);
		msleep(15);
		fp_power_set(fp, true);
		fp_hw_reset(fp, 5);
		break;
	case FP_IOC_ENABLE_IRQ:
		if (!fp->irq_enabled && fp->irq > 0) {
			enable_irq(fp->irq);
			fp->irq_enabled = true;
		}
		break;
	case FP_IOC_DISABLE_IRQ:
		if (fp->irq_enabled && fp->irq > 0) {
			disable_irq_nosync(fp->irq);
			fp->irq_enabled = false;
		}
		break;
	case FP_IOC_ENABLE_SPI_CLK:
		fp_spi_clk_set(fp, true);
		break;
	case FP_IOC_DISABLE_SPI_CLK:
		fp_spi_clk_set(fp, false);
		break;
	case FP_IOC_ENABLE_POWER:
		fp_power_set(fp, true);
		break;
	case FP_IOC_DISABLE_POWER:
		fp_power_set(fp, false);
		break;
	case FP_IOC_RESET_GPIO_LOW:
		if (fp->reset_gpio)
			gpiod_set_value_cansleep(fp->reset_gpio, 0);
		break;
	case FP_IOC_RESET_GPIO_HIGH:
		if (fp->reset_gpio)
			gpiod_set_value_cansleep(fp->reset_gpio, 1);
		break;
	case FP_IOC_RD_IRQ_VALUE:
		val32 = fp->irq_gpio ? gpiod_get_value(fp->irq_gpio) : 0;
		if (copy_to_user((void __user *)arg, &val32, sizeof(val32)))
			ret = -EFAULT;
		break;
	case FP_IOC_WAKELOCK_ENABLE:
		if (fp->ws)
			pm_wakeup_ws_event(fp->ws, 1500, false);
		break;
	case FP_IOC_WAKELOCK_DISABLE:
		if (fp->ws)
			__pm_relax(fp->ws);
		break;
	case FP_IOC_GET_FW_INFO:
		val8 = 0;
		if (copy_to_user((void __user *)arg, &val8, sizeof(val8)))
			ret = -EFAULT;
		break;
	case FP_IOC_ENTER_SLEEP_MODE:
	default:
		break;
	}
	mutex_unlock(&fp->lock);
	return ret;
}

static int fp_open(struct inode *inode, struct file *filp)
{
	return 0;
}

static int fp_release(struct inode *inode, struct file *filp)
{
	return 0;
}

static const struct file_operations fp_fops = {
	.owner = THIS_MODULE,
	.open = fp_open,
	.release = fp_release,
	.unlocked_ioctl = fp_ioctl,
	.compat_ioctl = fp_ioctl,
};

static int goodix_fp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct goodix_fp_dev *fp;
	int ret;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;

	fp->dev = dev;
	mutex_init(&fp->lock);

	fp->ldo_num = 4;
	fp->ldo_mv = 3000;
	of_property_read_u32(dev->of_node, "gf,ext-pmic-ldo-num", &fp->ldo_num);
	of_property_read_u32(dev->of_node, "gf,ext-pmic-ldo-mv-max", &fp->ldo_mv);

	fp->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(fp->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(fp->reset_gpio),
				     "failed to get fp reset gpio\n");

	fp->irq_gpio = devm_gpiod_get_optional(dev, "irq", GPIOD_IN);
	if (IS_ERR(fp->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(fp->irq_gpio),
				     "failed to get fp irq gpio\n");

	fp->pctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(fp->pctrl))
		fp->cs_func = pinctrl_lookup_state(fp->pctrl, "gf_cs_func");
	else
		fp->pctrl = NULL;
	if (IS_ERR(fp->cs_func))
		fp->cs_func = NULL;

	fp->spi_parent_clk = devm_clk_get_optional(dev, "parent-clk");
	fp->spi_sel_clk = devm_clk_get_optional(dev, "sel-clk");
	fp->spi_clk = devm_clk_get_optional(dev, "spi-clk");
	if (IS_ERR(fp->spi_parent_clk))
		return dev_err_probe(dev, PTR_ERR(fp->spi_parent_clk), "parent-clk\n");
	if (IS_ERR(fp->spi_sel_clk))
		return dev_err_probe(dev, PTR_ERR(fp->spi_sel_clk), "sel-clk\n");
	if (IS_ERR(fp->spi_clk))
		return dev_err_probe(dev, PTR_ERR(fp->spi_clk), "spi-clk\n");

	fp->irq = platform_get_irq_optional(pdev, 0);
	if (fp->irq <= 0 && fp->irq_gpio)
		fp->irq = gpiod_to_irq(fp->irq_gpio);

	fp->ws = wakeup_source_register(dev, "goodix_fp_ws");

	if (fp->irq > 0) {
		ret = devm_request_threaded_irq(dev, fp->irq, NULL,
						fp_irq_handler,
						IRQF_TRIGGER_RISING | IRQF_ONESHOT,
						FP_DEV_NAME, fp);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request fp irq\n");
		enable_irq_wake(fp->irq);
		disable_irq_nosync(fp->irq);
		fp->irq_enabled = false;
	}

	fp->miscdev.minor = MISC_DYNAMIC_MINOR;
	fp->miscdev.name = FP_DEV_NAME;
	fp->miscdev.fops = &fp_fops;
	ret = misc_register(&fp->miscdev);
	if (ret) {
		wakeup_source_unregister(fp->ws);
		return ret;
	}

	platform_set_drvdata(pdev, fp);
	g_fp = fp;

	fp_netlink_init(fp);
	fp->disp_nb.notifier_call = fp_disp_notifier_cb;
	mtk_disp_notifier_register("goodix_fp", &fp->disp_nb);
	fp->fp_id_proc = proc_create_single("fp_id", 0444, NULL, goodix_fp_id_show);

	dev_info(dev, "Goodix G_3956 /dev/%s ready (irq=%d ldo=%u@%umV)\n",
		 FP_DEV_NAME, fp->irq, fp->ldo_num, fp->ldo_mv);
	return 0;
}

static void goodix_fp_remove(struct platform_device *pdev)
{
	struct goodix_fp_dev *fp = platform_get_drvdata(pdev);

	mtk_disp_notifier_unregister(&fp->disp_nb);
	if (fp->fp_id_proc)
		proc_remove(fp->fp_id_proc);
	misc_deregister(&fp->miscdev);
	if (fp->nl_sk) {
		netlink_kernel_release(fp->nl_sk);
		fp->nl_sk = NULL;
	}
	fp_spi_clk_set(fp, false);
	fp_power_set(fp, false);
	if (fp->ws)
		wakeup_source_unregister(fp->ws);
	if (g_fp == fp)
		g_fp = NULL;
}

static const struct of_device_id goodix_fp_of_match[] = {
	{ .compatible = "goodix,goodix_fp" },
	{ }
};
MODULE_DEVICE_TABLE(of, goodix_fp_of_match);

static struct platform_driver goodix_fp_driver = {
	.probe = goodix_fp_probe,
	.remove = goodix_fp_remove,
	.driver = {
		.name = FP_DEV_NAME,
		.of_match_table = goodix_fp_of_match,
	},
};
module_platform_driver(goodix_fp_driver);

MODULE_DESCRIPTION("Goodix G_3956 TEE Fingerprint Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
