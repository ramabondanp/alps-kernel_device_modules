// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2023 Transsion Inc.
 */

#include <linux/gpio.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/printk.h>

#include "splitswitch-gpio.h"

/* tran_typec_type in the tran-audio-controller node */
#define TRAN_TYPEC_DIO1520	3

struct splitswitch_gpio_priv {
	/* Swaps the microphone and ground contacts (SBU1/SBU2). */
	int mic_gnd_switch_dio1520;
	/* Routes D+/D- to the codec when high and to USB when low. */
	int audio_usb_switch_dio32020;
	bool ready;
};

static struct splitswitch_gpio_priv g_splitswitch_gpio_data;

bool tran_splitswitch_support(void)
{
	/* Pairs with the release in probe so the GPIO numbers are visible. */
	return smp_load_acquire(&g_splitswitch_gpio_data.ready);
}
EXPORT_SYMBOL(tran_splitswitch_support);

void tran_splitswitch_set_gpio(int cmd)
{
	struct splitswitch_gpio_priv *priv = &g_splitswitch_gpio_data;

	if (!tran_splitswitch_support())
		return;

	switch (cmd) {
	case ANA_TYPEC_PLUG_IN:
		gpio_set_value(priv->audio_usb_switch_dio32020, 1);
		break;
	case ANA_TYPEC_PLUG_OUT:
		gpio_set_value(priv->mic_gnd_switch_dio1520, 0);
		gpio_set_value(priv->audio_usb_switch_dio32020, 0);
		break;
	case ANA_TYPEC_ACCDET_CHECK_0:
	case ANA_TYPEC_NO_MIC:
		gpio_set_value(priv->mic_gnd_switch_dio1520, 0);
		break;
	case ANA_TYPEC_ACCDET_CHECK_1:
		gpio_set_value(priv->mic_gnd_switch_dio1520, 1);
		break;
	default:
		return;
	}

	pr_info("%s() cmd=%d, audio_usb_switch=%d, mic_gnd_switch=%d\n",
		__func__, cmd, gpio_get_value(priv->audio_usb_switch_dio32020),
		gpio_get_value(priv->mic_gnd_switch_dio1520));
}
EXPORT_SYMBOL(tran_splitswitch_set_gpio);

static int splitswitch_request_gpio(struct device *dev, struct device_node *np,
				    const char *name)
{
	int gpio, ret;

	gpio = of_get_named_gpio(np, name, 0);
	if (gpio < 0)
		return dev_err_probe(dev, gpio, "failed to get %s\n", name);

	/* gpiolib ignores writes to a line that is not an output. */
	ret = devm_gpio_request_one(dev, gpio, GPIOF_OUT_INIT_LOW, name);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request %s\n", name);

	return gpio;
}

static int sliptswitch_gpio_probe(struct platform_device *pdev)
{
	struct splitswitch_gpio_priv *priv = &g_splitswitch_gpio_data;
	struct device *dev = &pdev->dev;
	struct device_node *np;
	u32 type = 0;
	int ret = 0;

	/* The switch type and GPIOs live in the audio controller node. */
	np = of_find_compatible_node(NULL, NULL, "tran-audio-controller");
	if (!np)
		return -ENODEV;

	if (of_property_read_u32(np, "tran_typec_type", &type) ||
	    type != TRAN_TYPEC_DIO1520) {
		dev_info(dev, "no DIO1520 switch, tran_typec_type=%u\n", type);
		goto out;
	}

	ret = splitswitch_request_gpio(dev, np, "audio_usb_switch_dio32020");
	if (ret < 0)
		goto out;
	priv->audio_usb_switch_dio32020 = ret;

	ret = splitswitch_request_gpio(dev, np, "mic_gnd_switch_dio1520");
	if (ret < 0)
		goto out;
	priv->mic_gnd_switch_dio1520 = ret;

	/* Pairs with the acquire in tran_splitswitch_support(). */
	smp_store_release(&priv->ready, true);
	ret = 0;
out:
	of_node_put(np);
	return ret;
}

static const struct of_device_id sliptswitch_gpio_match[] = {
	{ .compatible = "transsion,sliptswitch-gpio-audioswitch", },
	{ },
};
MODULE_DEVICE_TABLE(of, sliptswitch_gpio_match);

static struct platform_driver sliptswitch_gpio_driver = {
	.probe = sliptswitch_gpio_probe,
	.driver = {
		.name = "sliptswitch_gpio",
		.of_match_table = sliptswitch_gpio_match,
		/* Consumers cannot cope with the GPIOs going away. */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(sliptswitch_gpio_driver);

MODULE_DESCRIPTION("SLIPTSWITCH GPIO Driver");
MODULE_AUTHOR("transsion.com");
MODULE_LICENSE("GPL v2");
