// SPDX-License-Identifier: GPL-2.0-only
/*
 * Parade PS8743 USB3/DP mux + orientation switch driver (A523 Trimui "usb/dp" port)
 *
 * Register map from the PS8742 datasheet (docs/hcx_1717385596000.pdf, PS8743 is
 * the same family, chip ID 0x41/0x87) and the Chromium EC ps874x driver
 * (docs/usb_mux_ps874x.[ch]).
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

#define PS8743_REG_MODE			0x00
#define PS8743_MODE_POLARITY_INVERTED	BIT(2)
#define PS8743_MODE_FLIP_PIN_ENABLED	BIT(3)
#define PS8743_MODE_USB_ENABLED		BIT(4)
#define PS8743_MODE_CE_USB_ENABLED	BIT(5)
#define PS8743_MODE_DP_ENABLED		BIT(6)
#define PS8743_MODE_CE_DP_ENABLED	BIT(7)

#define PS8743_REG_STATUS		0x09
#define PS8743_STATUS_POLARITY_INVERTED	BIT(2)
#define PS8743_STATUS_USB_ENABLED	BIT(3)
#define PS8743_STATUS_DP_ENABLED	BIT(4)
#define PS8743_STATUS_HPD_ASSERTED	BIT(7)

#define PS8743_REG_CHIP_ID1		0xf2
#define PS8743_REG_CHIP_ID2		0xf3

static const struct regmap_config ps8743_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xf3,
};

struct ps8743 {
	struct device *dev;
	struct regmap *regmap;
	struct typec_switch_dev *sw;
	struct typec_mux_dev *mux;
	struct mutex lock;	/* serialize mode updates */
	bool flipped;
};

static int ps8743_write_mode(struct ps8743 *ps8743, bool usb, bool dp)
{
	unsigned int val = PS8743_MODE_FLIP_PIN_ENABLED;

	if (usb)
		val |= PS8743_MODE_USB_ENABLED | PS8743_MODE_CE_USB_ENABLED;
	if (dp)
		val |= PS8743_MODE_DP_ENABLED | PS8743_MODE_CE_DP_ENABLED;
	if (ps8743->flipped)
		val |= PS8743_MODE_POLARITY_INVERTED;

	return regmap_write(ps8743->regmap, PS8743_REG_MODE, val);
}

static int ps8743_sw_set(struct typec_switch_dev *sw, enum typec_orientation orientation)
{
	struct ps8743 *ps8743 = typec_switch_get_drvdata(sw);
	bool flipped = (orientation == TYPEC_ORIENTATION_REVERSE);
	int ret;

	mutex_lock(&ps8743->lock);
	if (ps8743->flipped != flipped) {
		ps8743->flipped = flipped;
		ret = ps8743_write_mode(ps8743, true, true);
	} else {
		ret = 0;
	}
	mutex_unlock(&ps8743->lock);

	return ret;
}

static int ps8743_mux_set(struct typec_mux_dev *mux, struct typec_mux_state *state)
{
	struct ps8743 *ps8743 = typec_mux_get_drvdata(mux);
	bool usb = true, dp = false;
	int ret;

	if (state->alt && state->alt->svid == USB_TYPEC_DP_SID)
		dp = true;	/* any DP pin config carries DP on the mux */

	mutex_lock(&ps8743->lock);
	ret = ps8743_write_mode(ps8743, usb, dp);
	mutex_unlock(&ps8743->lock);

	return ret;
}

static int ps8743_probe(struct i2c_client *client)
{
	struct ps8743 *ps8743;
	struct typec_switch_desc sw_desc = { };
	struct typec_mux_desc mux_desc = { };
	unsigned int id1, id2;
	int ret;

	ps8743 = devm_kzalloc(&client->dev, sizeof(*ps8743), GFP_KERNEL);
	if (!ps8743)
		return -ENOMEM;

	ps8743->dev = &client->dev;
	ps8743->regmap = devm_regmap_init_i2c(client, &ps8743_regmap_config);
	if (IS_ERR(ps8743->regmap))
		return PTR_ERR(ps8743->regmap);

	ret = regmap_read(ps8743->regmap, PS8743_REG_CHIP_ID1, &id1);
	if (!ret)
		ret = regmap_read(ps8743->regmap, PS8743_REG_CHIP_ID2, &id2);
	if (ret)
		return ret;
	dev_info(&client->dev, "PS8743 chip id 0x%02x%02x\n", id1, id2);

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
