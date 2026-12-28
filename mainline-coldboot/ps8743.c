// SPDX-License-Identifier: GPL-2.0-only
/*
 * Parade PS8743 USB3/DP mux + orientation switch driver (A523 Trimui "usb/dp" port)
 *
 * Modelled on drivers/usb/typec/mux/ps883x.c. The PS8743 sits between the
 * SoC's combo PHY / DP source and the USB-C connector: it routes the
 * SuperSpeed lanes to USB3 or DP depending on the alt-mode pin assignment,
 * and flips orientation.
 *
 * Register offsets marked TODO need the PS8743 datasheet (not yet in docs/).
 *
 * Copyright (C) 2026 Midgy BALON
 */

#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/usb/typec.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>

/* TODO: confirm against the PS8743 datasheet */
#define PS8743_REG_MODE			0x00	/* port mode / lane routing */
#define PS8743_MODE_USB3		0x00
#define PS8743_MODE_DP			BIT(0)
#define PS8743_MODE_USB3_DP		BIT(1)
#define PS8743_REG_ORIENTATION		0x01	/* orientation switch */
#define PS8743_ORIENTATION_NORMAL	0x00
#define PS8743_ORIENTATION_FLIPPED	BIT(0)

static const struct regmap_config ps8743_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x01,
};

struct ps8743 {
	struct device *dev;
	struct regmap *regmap;
	struct typec_switch_dev *sw;
	struct typec_mux_dev *mux;
	struct mutex lock;	/* serialize mode/orientation updates */
	enum typec_orientation orientation;
};

static int ps8743_set_orientation(struct ps8743 *ps8743)
{
	unsigned int val = (ps8743->orientation == TYPEC_ORIENTATION_REVERSE)
		? PS8743_ORIENTATION_FLIPPED : PS8743_ORIENTATION_NORMAL;

	return regmap_write(ps8743->regmap, PS8743_REG_ORIENTATION, val);
}

static int ps8743_sw_set(struct typec_switch_dev *sw, enum typec_orientation orientation)
{
	struct ps8743 *ps8743 = typec_switch_get_drvdata(sw);
	int ret;

	mutex_lock(&ps8743->lock);
	ps8743->orientation = orientation;
	ret = ps8743_set_orientation(ps8743);
	mutex_unlock(&ps8743->lock);

	return ret;
}

static int ps8743_mux_set(struct typec_mux_dev *mux, struct typec_mux_state *state)
{
	struct ps8743 *ps8743 = typec_mux_get_drvdata(mux);
	unsigned int mode;
	int ret;

	switch (state->alt->svid) {
	case USB_TYPEC_DP_SID:
		/* pin D = 2-lane DP only; C/E = USB3 + 4-lane DP */
		mode = (state->mode == TYPEC_DP_STATE_D) ? PS8743_MODE_DP : PS8743_MODE_USB3_DP;
		break;
	default:
		mode = PS8743_MODE_USB3;
		break;
	}

	mutex_lock(&ps8743->lock);
	ret = regmap_write(ps8743->regmap, PS8743_REG_MODE, mode);
	if (!ret)
		ret = ps8743_set_orientation(ps8743);
	mutex_unlock(&ps8743->lock);

	return ret;
}

static int ps8743_probe(struct i2c_client *client)
{
	struct ps8743 *ps8743;
	struct typec_switch_desc sw_desc = { };
	struct typec_mux_desc mux_desc = { };
	int ret;

	ps8743 = devm_kzalloc(&client->dev, sizeof(*ps8743), GFP_KERNEL);
	if (!ps8743)
		return -ENOMEM;

	ps8743->dev = &client->dev;
	ps8743->regmap = devm_regmap_init_i2c(client, &ps8743_regmap_config);
	if (IS_ERR(ps8743->regmap))
		return PTR_ERR(ps8743->regmap);

	mutex_init(&ps8743->lock);
	i2c_set_clientdata(client, ps8743);

	sw_desc.drvdata = ps8743;
	sw_desc.set = ps8743_sw_set;
	ps8743->sw = typec_switch_register(ps8743->dev, &sw_desc);
	if (IS_ERR(ps8743->sw)) {
		ret = PTR_ERR(ps8743->sw);
		goto err;
	}

	mux_desc.drvdata = ps8743;
	mux_desc.set = ps8743_mux_set;
	ps8743->mux = typec_mux_register(ps8743->dev, &mux_desc);
	if (IS_ERR(ps8743->mux)) {
		ret = PTR_ERR(ps8743->mux);
		goto err_unregister_sw;
	}

	return 0;

err_unregister_sw:
	typec_switch_unregister(ps8743->sw);
err:
	return ret;
}

static void ps8743_remove(struct i2c_client *client)
{
	struct ps8743 *ps8743 = i2c_get_clientdata(client);

	typec_mux_unregister(ps8743->mux);
	typec_switch_unregister(ps8743->sw);
}

static const struct of_device_id ps8743_of_match[] = {
	{ .compatible = "parade,ps8743" },
	{ }
};
MODULE_DEVICE_TABLE(of, ps8743_of_match);

static struct i2c_driver ps8743_driver = {
	.driver = {
		.name = "ps8743",
		.of_match_table = ps8743_of_match,
	},
	.probe = ps8743_probe,
	.remove = ps8743_remove,
};
module_i2c_driver(ps8743_driver);

MODULE_DESCRIPTION("Parade PS8743 USB3/DP mux driver");
MODULE_AUTHOR("Midgy BALON <midgy971@gmail.com>");
MODULE_LICENSE("GPL");
