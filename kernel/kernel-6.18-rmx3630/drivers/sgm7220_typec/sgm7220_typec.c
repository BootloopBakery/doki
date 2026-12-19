// SPDX-License-Identifier: GPL-2.0
/*
 * SGM7220 / TUSB320 USB Type-C CC Controller Driver
 * Clean mainline-style Linux 6.18 GKI DDK driver for realme 10 4G (RMX3630).
 *
 * Registers both a standard Linux Type-C class port (/sys/class/typec/port0)
 * for Android's USB HAL and drives the usb_role_switch on extcon_usb via OF graph.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/usb/role.h>
#include <linux/usb/typec.h>

#define SGM7220_REG_ID		0x00 /* 8 bytes ASCII ID */
#define SGM7220_REG_MOD		0x08
#define SGM7220_REG_INT		0x09
#define SGM7220_REG_SET		0x0a

#define SGM7220_CURR_MODE_SHIFT	6
#define SGM7220_CURR_MODE_MASK	0x03

#define SGM7220_INT_STATUS	BIT(4)
#define SGM7220_CABLE_DIR_BIT	BIT(5)
#define SGM7220_ATTACH_SHIFT	6
#define SGM7220_ATTACH_MASK	0x03
#define SGM7220_ATTACH_NONE	0x00
#define SGM7220_ATTACH_DFP	0x01 /* Host (source VBUS) */
#define SGM7220_ATTACH_UFP	0x02 /* Device (sink / peripheral / ADB) */
#define SGM7220_ATTACH_ACC	0x03

#define SGM7220_MODE_UFP	(0x01 << 4)
#define SGM7220_MODE_DFP	(0x02 << 4)
#define SGM7220_MODE_DRP	(0x03 << 4)
#define SGM7220_MODE_MASK	(0x03 << 4)

struct sgm7220_priv {
	struct i2c_client *client;
	struct mutex lock;
	struct usb_role_switch *role_sw;
	struct typec_port *port;
	struct typec_partner *partner;
	enum usb_role cur_role;
};

static enum typec_pwr_opmode sgm7220_curr_to_opmode(u8 mod_reg)
{
	switch ((mod_reg >> SGM7220_CURR_MODE_SHIFT) & SGM7220_CURR_MODE_MASK) {
	case 0x01:
		return TYPEC_PWR_MODE_1_5A;
	case 0x03:
		return TYPEC_PWR_MODE_3_0A;
	default:
		return TYPEC_PWR_MODE_USB;
	}
}

static void sgm7220_update_typec(struct sgm7220_priv *priv, u8 attach,
				 u8 int_reg, u8 mod_reg)
{
	struct typec_partner_desc desc = { .usb_pd = 0 };

	if (!priv->port)
		return;

	if (attach == SGM7220_ATTACH_NONE) {
		if (priv->partner) {
			typec_unregister_partner(priv->partner);
			priv->partner = NULL;
		}
		typec_set_orientation(priv->port, TYPEC_ORIENTATION_NONE);
		typec_set_pwr_opmode(priv->port, TYPEC_PWR_MODE_USB);
		typec_set_data_role(priv->port, TYPEC_DEVICE);
		typec_set_pwr_role(priv->port, TYPEC_SINK);
		return;
	}

	typec_set_orientation(priv->port,
			      (int_reg & SGM7220_CABLE_DIR_BIT) ?
			      TYPEC_ORIENTATION_REVERSE :
			      TYPEC_ORIENTATION_NORMAL);
	typec_set_pwr_opmode(priv->port, sgm7220_curr_to_opmode(mod_reg));

	if (attach == SGM7220_ATTACH_DFP) {
		typec_set_data_role(priv->port, TYPEC_HOST);
		typec_set_pwr_role(priv->port, TYPEC_SOURCE);
	} else {
		typec_set_data_role(priv->port, TYPEC_DEVICE);
		typec_set_pwr_role(priv->port, TYPEC_SINK);
	}

	if (!priv->partner) {
		struct typec_partner *p = typec_register_partner(priv->port, &desc);

		if (!IS_ERR(p))
			priv->partner = p;
	}
}

static void sgm7220_sync_role(struct sgm7220_priv *priv)
{
	int int_reg, mod_reg;
	u8 attach;
	enum usb_role role;

	mutex_lock(&priv->lock);
	int_reg = i2c_smbus_read_byte_data(priv->client, SGM7220_REG_INT);
	if (int_reg < 0) {
		mutex_unlock(&priv->lock);
		return;
	}
	mod_reg = i2c_smbus_read_byte_data(priv->client, SGM7220_REG_MOD);
	if (mod_reg < 0)
		mod_reg = 0;

	/* Clear latched interrupt bit (write 1 to clear) */
	if (int_reg & SGM7220_INT_STATUS)
		i2c_smbus_write_byte_data(priv->client, SGM7220_REG_INT,
					  (u8)int_reg);

	attach = ((u8)int_reg >> SGM7220_ATTACH_SHIFT) & SGM7220_ATTACH_MASK;
	switch (attach) {
	case SGM7220_ATTACH_DFP:
		role = USB_ROLE_HOST;
		break;
	case SGM7220_ATTACH_UFP:
		role = USB_ROLE_DEVICE;
		break;
	default:
		role = USB_ROLE_NONE;
		break;
	}

	sgm7220_update_typec(priv, attach, (u8)int_reg, (u8)mod_reg);

	if (role != priv->cur_role) {
		priv->cur_role = role;
		dev_info(&priv->client->dev, "sgm7220: attach=%u -> role=%s\n",
			 attach, usb_role_string(role));
		if (priv->role_sw)
			usb_role_switch_set_role(priv->role_sw, role);
	}
	mutex_unlock(&priv->lock);
}

static int sgm7220_dr_set(struct typec_port *port, enum typec_data_role role)
{
	struct sgm7220_priv *priv = typec_get_drvdata(port);
	enum usb_role urole = (role == TYPEC_HOST) ? USB_ROLE_HOST : USB_ROLE_DEVICE;

	mutex_lock(&priv->lock);
	priv->cur_role = urole;
	if (priv->role_sw)
		usb_role_switch_set_role(priv->role_sw, urole);
	typec_set_data_role(port, role);
	mutex_unlock(&priv->lock);
	return 0;
}

static int sgm7220_port_type_set(struct typec_port *port, enum typec_port_type type)
{
	struct sgm7220_priv *priv = typec_get_drvdata(port);
	int val;
	u8 mode;

	switch (type) {
	case TYPEC_PORT_SRC:
		mode = SGM7220_MODE_DFP;
		break;
	case TYPEC_PORT_SNK:
		mode = SGM7220_MODE_UFP;
		break;
	default:
		mode = SGM7220_MODE_DRP;
		break;
	}

	mutex_lock(&priv->lock);
	val = i2c_smbus_read_byte_data(priv->client, SGM7220_REG_SET);
	if (val >= 0)
		i2c_smbus_write_byte_data(priv->client, SGM7220_REG_SET,
					  ((u8)val & ~SGM7220_MODE_MASK) | mode);
	mutex_unlock(&priv->lock);
	return val < 0 ? val : 0;
}

static const struct typec_operations sgm7220_typec_ops = {
	.dr_set = sgm7220_dr_set,
	.port_type_set = sgm7220_port_type_set,
};

static irqreturn_t sgm7220_irq_handler(int irq, void *data)
{
	sgm7220_sync_role(data);
	return IRQ_HANDLED;
}

static void sgm7220_put_role_sw(void *data)
{
	usb_role_switch_put(data);
}

static void sgm7220_unreg_port(void *data)
{
	struct sgm7220_priv *priv = data;

	if (priv->partner) {
		typec_unregister_partner(priv->partner);
		priv->partner = NULL;
	}
	if (priv->port) {
		typec_unregister_port(priv->port);
		priv->port = NULL;
	}
}

static int sgm7220_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sgm7220_priv *priv;
	struct typec_capability cap = { };
	u8 id[9] = { 0 };
	int ret, val;

	ret = i2c_smbus_read_i2c_block_data(client, SGM7220_REG_ID, 8, id);
	if (ret < 0)
		return dev_err_probe(dev, ret, "sgm7220 i2c probe failed\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	priv->cur_role = USB_ROLE_NONE;
	mutex_init(&priv->lock);
	i2c_set_clientdata(client, priv);

	priv->role_sw = usb_role_switch_get(dev);
	if (IS_ERR(priv->role_sw))
		return dev_err_probe(dev, PTR_ERR(priv->role_sw),
				     "waiting for usb_role_switch\n");
	if (priv->role_sw) {
		ret = devm_add_action_or_reset(dev, sgm7220_put_role_sw,
					       priv->role_sw);
		if (ret)
			return ret;
	}

	/* Register standard Linux Type-C port (/sys/class/typec/port0) */
	cap.type = TYPEC_PORT_DRP;
	cap.data = TYPEC_PORT_DRD;
	cap.revision = 0x0120; /* USB Type-C 1.2 */
	cap.prefer_role = TYPEC_SINK;
	cap.orientation_aware = true;
	cap.driver_data = priv;
	cap.ops = &sgm7220_typec_ops;
	cap.fwnode = dev_fwnode(dev);

	priv->port = typec_register_port(dev, &cap);
	if (IS_ERR(priv->port)) {
		dev_warn(dev, "typec_register_port failed: %ld (continuing with role_sw)\n",
			 PTR_ERR(priv->port));
		priv->port = NULL;
	} else {
		ret = devm_add_action_or_reset(dev, sgm7220_unreg_port, priv);
		if (ret)
			return ret;
	}

	/* Ensure DRP mode is enabled */
	val = i2c_smbus_read_byte_data(client, SGM7220_REG_SET);
	if (val >= 0) {
		u8 next = ((u8)val & ~SGM7220_MODE_MASK) | SGM7220_MODE_DRP;

		if (next != (u8)val)
			i2c_smbus_write_byte_data(client, SGM7220_REG_SET, next);
	}

	dev_info(dev, "SGM7220 Type-C CC detected (id='%8pE', typec=%s)\n",
		 id, priv->port ? "yes" : "no");
	sgm7220_sync_role(priv);

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						sgm7220_irq_handler,
						IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
						"sgm7220_irq", priv);
		if (ret)
			dev_warn(dev, "irq %d request failed: %d\n", client->irq, ret);
		else
			enable_irq_wake(client->irq);
	}

	return 0;
}

static const struct of_device_id sgm7220_of_match[] = {
	{ .compatible = "sgm,usb_type_c" },
	{ .compatible = "sgmicro,sgm7220" },
	{ }
};
MODULE_DEVICE_TABLE(of, sgm7220_of_match);

static const struct i2c_device_id sgm7220_id[] = {
	{ "sgm7220", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sgm7220_id);

static struct i2c_driver sgm7220_driver = {
	.probe = sgm7220_probe,
	.id_table = sgm7220_id,
	.driver = {
		.name = "sgm7220_typec",
		.of_match_table = sgm7220_of_match,
	},
};
module_i2c_driver(sgm7220_driver);

MODULE_DESCRIPTION("SGM7220 USB Type-C Controller Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
