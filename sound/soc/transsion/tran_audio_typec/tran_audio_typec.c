// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2023 Transsion Inc.
 *
 * Forwards USB-C audio accessory events to the analog switch and accdet.
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

#include "mt6368-accdet.h"
#include "splitswitch-gpio.h"
#include "tcpm.h"

struct tran_audio_typec {
	struct tcpc_device *tcpc;
	struct notifier_block nb;
};

static void splitswitch_set_headset_plug_in(bool plugged)
{
	pr_info("%s() audio plug %s\n", __func__, plugged ? "in" : "out");

	tran_splitswitch_set_gpio(plugged ? ANA_TYPEC_PLUG_IN :
				  ANA_TYPEC_PLUG_OUT);
	accdet_eint_callback_wrapper(plugged);
	/* Let accdet handle this event before the next one arrives. */
	msleep(100);
}

static int splitswitch_tcpc_event_changed(struct notifier_block *nb,
					  unsigned long event, void *data)
{
	struct tcp_notify *noti = data;
	u8 old_state, new_state;

	if (event != TCP_NOTIFY_TYPEC_STATE)
		return NOTIFY_OK;

	old_state = noti->typec_state.old_state;
	new_state = noti->typec_state.new_state;

	if (old_state == TYPEC_UNATTACHED && new_state == TYPEC_ATTACHED_AUDIO)
		splitswitch_set_headset_plug_in(true);
	else if (old_state == TYPEC_ATTACHED_AUDIO &&
		 new_state == TYPEC_UNATTACHED)
		splitswitch_set_headset_plug_in(false);

	return NOTIFY_OK;
}

static int tran_audio_typec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tran_audio_typec *priv;
	int ret;

	/* The switch driver may still be waiting for its GPIOs. */
	if (!tran_splitswitch_support())
		return dev_err_probe(dev, -EPROBE_DEFER, "switch not ready\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->tcpc = tcpc_dev_get_by_name("type_c_port0");
	if (!priv->tcpc)
		return dev_err_probe(dev, -EPROBE_DEFER, "tcpc not ready\n");

	priv->nb.notifier_call = splitswitch_tcpc_event_changed;
	ret = register_tcp_dev_notifier(priv->tcpc, &priv->nb,
					TCP_NOTIFY_TYPE_USB);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register notifier\n");

	platform_set_drvdata(pdev, priv);
	return 0;
}

static void tran_audio_typec_remove(struct platform_device *pdev)
{
	struct tran_audio_typec *priv = platform_get_drvdata(pdev);

	unregister_tcp_dev_notifier(priv->tcpc, &priv->nb, TCP_NOTIFY_TYPE_USB);
}

static struct platform_driver tran_audio_typec_driver = {
	.probe = tran_audio_typec_probe,
	.remove = tran_audio_typec_remove,
	.driver = {
		.name = "tran_audio_typec",
	},
};

static struct platform_device *tran_audio_typec_pdev;

static int __init tran_audio_typec_init(void)
{
	int ret;

	ret = platform_driver_register(&tran_audio_typec_driver);
	if (ret)
		return ret;

	/* The device tree has no node for the notifier itself. */
	tran_audio_typec_pdev =
		platform_device_register_simple("tran_audio_typec",
						PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(tran_audio_typec_pdev)) {
		platform_driver_unregister(&tran_audio_typec_driver);
		return PTR_ERR(tran_audio_typec_pdev);
	}

	return 0;
}
module_init(tran_audio_typec_init);

static void __exit tran_audio_typec_exit(void)
{
	platform_device_unregister(tran_audio_typec_pdev);
	platform_driver_unregister(&tran_audio_typec_driver);
}
module_exit(tran_audio_typec_exit);

MODULE_DESCRIPTION("tran audio typec");
MODULE_AUTHOR("transsion.com");
MODULE_LICENSE("GPL v2");
