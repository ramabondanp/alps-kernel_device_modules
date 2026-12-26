// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023 Transsion Inc.
 *
 * PCA TFCP protocol layer, matching X6871 stock pca_tfcp_ta.ko.
 *
 * Bridges tadapter_class ("tfcp_adapter") to tc_ta_class ("tfcp_ta") and
 * coordinates RFC D+/D- handshake/exit with tran_usb_ctrl ("usb_control")
 * via TRAN_PROP_USB_CTRL_RFC.
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "tc_adapter_class.h"
#include "tc_common_class.h"
#include "tc_misc_intf.h"
#include "tc_ta_class.h"
#include "tc_tcpc.h"

#define PCA_TFCP_DRV_VER	"1.0.0_G"
#define PCA_TFCP_TA_NAME	"tfcp_ta"
#define PCA_TFCP_ADAPTER_NAME	"tfcp_adapter"
#define PCA_TFCP_ENABLE_MV	5500
#define PCA_TFCP_ENABLE_MA	2200
#define PCA_TFCP_HARDRESET_MV	5300
#define PCA_TFCP_HARDRESET_MA	3000
#define PCA_TFCP_DEFAULT_RETRY	2

struct pca_tfcp_desc {
	bool support_cc;
	u32 vta_step;
	u32 ita_step;
	u32 ita_gap_per_vstep;
	bool pwr_lmt;
	bool support_meas_cap;
	bool support_status;
	u32 ita_gap_cv_mode;
	u32 retry_cnt_max;
};

struct pca_tfcp_info {
	struct device *dev;
	struct pca_tfcp_desc *desc;
	const char *adapter_name;
	struct tc_ta_classdev *ta_dev;
	struct tadapter_device *tadapter_dev;
	struct tran_device *usb_control;
	struct tran_device *adapter_control;
	struct tran_device *port_burn;
	struct tran_device *tc_charger;
	bool is_non_std;
	bool is_rfc_ta;
	bool det_done;
	int retry_cnt;
};

static int pca_tfcp_exit_rfc_mode(struct pca_tfcp_info *info)
{
	union com_propval val = { .intval = RFC_NONE };

	pr_info("%s\n", __func__);
	if (IS_ERR_OR_NULL(info->usb_control))
		return -ENODEV;

	return tran_dev_set_prop(info->usb_control, TRAN_PROP_USB_CTRL_RFC,
				 &val);
}

static void pca_tfcp_inform_related_module(struct pca_tfcp_info *info)
{
	union com_propval val = { .intval = info->is_rfc_ta };

	pr_info("%s\n", __func__);
	if (IS_ERR_OR_NULL(info->adapter_control))
		info->adapter_control = tran_get_by_name("adapter_control");
	if (IS_ERR_OR_NULL(info->port_burn))
		info->port_burn = tran_get_by_name("port_burn");

	if (!IS_ERR_OR_NULL(info->adapter_control))
		tran_dev_set_prop(info->adapter_control, TRAN_PROP_IS_RFC_TA,
				  &val);
	if (!IS_ERR_OR_NULL(info->port_burn))
		tran_dev_set_prop(info->port_burn, TRAN_PROP_IS_RFC_TA, &val);
}

static int pca_tfcp_enable_charging(struct tadapter_device *dev)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);
	int ret;

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	ret = tc_ta_device_set_voltage_current(info->ta_dev,
					       PCA_TFCP_ENABLE_MV,
					       PCA_TFCP_ENABLE_MA);
	if (ret < 0) {
		pr_info("set voltage current fail(%d)\n", ret);
		return ret;
	}

	pr_info("%s: en=%d %dmV, %dmA, ret=%d\n", __func__, 1,
		PCA_TFCP_ENABLE_MV, PCA_TFCP_ENABLE_MA, ret);
	return 0;
}

static int pca_tfcp_get_status(struct tadapter_device *dev,
			       struct tadapter_status *sta)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);
	u32 status = 0, temp = 0;
	int ret;

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	ret = tc_ta_device_get_status(info->ta_dev, &status);
	if (ret < 0) {
		pr_info("get status fail(%d)\n", ret);
		return ret;
	}

	ret = tc_ta_device_get_temp1(info->ta_dev, &temp);
	if (ret < 0) {
		pr_info("get temp fail(%d)\n", ret);
		pr_info("get temperature fail(%d)\n", ret);
		return ret;
	}

	sta->temperature = temp;
	pr_info("pca_tfcp_get_temperature: %d degree\n", sta->temperature);

	sta->cc_mode = !!(status & BIT(0));
	sta->ocp = !!((status >> 20) & 0x1);
	sta->otp = !!(status & 0x60000);
	sta->ovp = !!((status >> 16) & 0x1);
	sta->cable_capability = (status >> 8) & 0x3;

	pr_info("%s:0x%x 0x%x\n", __func__, status, sta->cable_capability);
	return 0;
}

static int pca_tfcp_set_cap(struct tadapter_device *dev,
			    enum tadapter_cap_type type, int mV, int mA)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);
	int ret;

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	ret = tc_ta_device_set_voltage_current(info->ta_dev, mV, mA);
	if (ret < 0) {
		pr_info("set voltage current fail(%d)\n", ret);
		return ret;
	}

	pr_info("%s: %dmV, %dmA,ret=%d\n", __func__, mV, mA, ret);
	return 0;
}

static int pca_tfcp_get_measure_cap(struct tadapter_device *dev,
				    int *mV, int *mA)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);
	int ret;

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	ret = tc_ta_device_get_output_voltage_current(info->ta_dev,
						      (u32 *)mV, (u32 *)mA);
	if (ret < 0) {
		pr_info("get output voltage current fail(%d)\n", ret);
		return ret;
	}

	pr_info("%s: %dmV, %dmA\n", __func__, *mV, *mA);
	return 0;
}

static int pca_tfcp_authenticate_ta(struct tadapter_device *dev,
				    struct tadapter_auth_data *data)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);
	union com_propval protocol_done = { .intval = 1 };
	u8 mfinfo[8] = { 0 };
	u8 fwcode[5] = { 0 };
	u32 vmin = 0, vmax = 0, imax = 0, pwr = 0, dur = 0;
	int alias_type = 0, pd_type, ret, i;
	bool is_ip33;

	pr_info("%s: ++\n", __func__);

	if (tc_get_alias_type() == TC_WIRELESS) {
		pr_info("%s: wireless charger, ignore\n", __func__);
		return -ENODEV;
	}

	if (IS_ERR_OR_NULL(info))
		return -EINVAL;

	if (!info->is_rfc_ta) {
		alias_type = tc_get_alias_type();

		if (IS_ERR_OR_NULL(info->tc_charger))
			info->tc_charger = tran_get_by_name("tc_charger");

		if (IS_ERR_OR_NULL(info->tc_charger)) {
			pr_info("get tc_charger dev fail\n");
		} else {
			tran_dev_get_prop(info->tc_charger,
					  TRAN_PROP_PROTOCOL_DONE_STATUS,
					  &protocol_done);
		}

		if (alias_type == TC_NON_STD) {
			pr_info("is non_std adapter\n");
			info->retry_cnt = 0;
			info->is_non_std = true;
			info->is_rfc_ta = false;
		} else if (alias_type == TC_DCP) {
			info->is_non_std = false;
			pd_type = tc_get_pd_type();
			if (pd_type == TC_PD_CONNECT_PE_READY_SNK ||
			    pd_type == TC_PD_CONNECT_PE_READY_SNK_PD30 ||
			    pd_type == TC_PD_CONNECT_PE_READY_SNK_APDO) {
				pr_info("is PD adapter, ignore check, pd state = %d\n",
					pd_type);
				info->is_rfc_ta = false;
			} else if (info->retry_cnt > info->desc->retry_cnt_max) {
				pr_info("rfc retry exceed %d\n",
					info->retry_cnt);
				info->is_rfc_ta = false;
			} else {
				for (i = 0; i <= info->desc->retry_cnt_max; i++) {
					union com_propval rfc = {
						.intval = RFC_HANDSHAKE,
					};

					ret = tran_dev_set_prop(info->usb_control,
								TRAN_PROP_USB_CTRL_RFC,
								&rfc);
					if (ret == 0) {
						info->is_rfc_ta = true;
						break;
					}
					pca_tfcp_exit_rfc_mode(info);
					info->retry_cnt++;
				}

				if (info->is_rfc_ta) {
					pr_info("rfc adapter detect succ, retry=%d\n",
						info->retry_cnt);
					pca_tfcp_inform_related_module(info);
				} else {
					pr_info("not rfc adapter, exit rfc mode\n");
					pca_tfcp_exit_rfc_mode(info);
				}
			}
		} else {
			pr_info("not dcp adapter(%d)\n", alias_type);
			info->is_non_std = false;
			info->is_rfc_ta = false;
		}
	} else {
		pr_info("already rfc adapter\n");
	}

	WRITE_ONCE(info->det_done, alias_type != TC_NON_STD || protocol_done.intval);

	if (!info->is_rfc_ta)
		return -ENODEV;

	if (!info->ta_dev) {
		info->ta_dev = tc_ta_device_get_by_name(PCA_TFCP_TA_NAME);
		if (!info->ta_dev) {
			pr_info("get tfcp_ta dev fail\n");
			return -ENODEV;
		}
	}

	tc_ta_device_get_mfinfo(info->ta_dev, mfinfo, sizeof(mfinfo));
	is_ip33 = (memcmp(mfinfo, "ABCDIP33", 8) == 0);
	pr_info("is_ip33_tadapter = %d\n", is_ip33);

	if (is_ip33) {
		ret = pca_tfcp_enable_charging(dev);
		if (ret < 0) {
			pr_info("enable charging fail(%d)\n", ret);
			return -ENETUNREACH;
		}
	} else {
		ret = tc_ta_device_authentication(info->ta_dev);
		if (ret < 0) {
			pr_info("ta authentication fail(%d)\n", ret);
			return -ENETUNREACH;
		}
	}

	ret = tc_ta_device_get_fwcode(info->ta_dev, fwcode, 4);
	if (ret < 0) {
		pr_info("get fwcode fail(%d)\n", ret);
		return ret;
	}
	fwcode[4] = '\0';
	pr_info("fwcode=%s\n", fwcode);

	ret = tc_ta_device_get_min_voltage(info->ta_dev, &vmin);
	if (ret < 0) {
		pr_info("get min voltage fail(%d)\n", ret);
		return ret;
	}

	ret = tc_ta_device_get_max_voltage(info->ta_dev, &vmax);
	if (ret < 0) {
		pr_info("get max voltage fail(%d)\n", ret);
		return ret;
	}

	ret = tc_ta_device_get_max_current(info->ta_dev, &imax);
	if (ret < 0) {
		pr_info("get max current fail(%d)\n", ret);
		return ret;
	}

	ret = tc_ta_device_get_power_limit(info->ta_dev, &pwr);
	if (ret < 0) {
		pr_info("get power limit fail(%d)\n", ret);
		return ret;
	}

	ret = tc_ta_device_get_max_power_duration(info->ta_dev, &dur);
	if (ret < 0) {
		pr_info("get max power duration fail(%d)\n", ret);
		return ret;
	}

	pr_info("tfcp boundary,%dW %d mv ~ %d mv, %d ma %d %d %d, max_power_duration %d\n",
		pwr, vmin, vmax, imax,
		data->vcap_min, data->vcap_max, data->icap_min, dur);

	if (vmin > data->vcap_min || vmax < data->vcap_max ||
	    imax < data->icap_min) {
		pr_info("%s: capability out of range\n", __func__);
		return -EINVAL;
	}

	data->vta_min = vmin;
	data->vta_max = vmax;
	data->ita_max = imax;
	data->pwr_lmt = info->desc->pwr_lmt;
	data->pdp = (u8)pwr;
	data->support_meas_cap = info->desc->support_meas_cap;
	data->support_status = info->desc->support_status;
	data->support_cc = info->desc->support_cc;
	data->vta_step = info->desc->vta_step;
	data->ita_step = info->desc->ita_step;
	data->ita_gap_per_vstep = info->desc->ita_gap_per_vstep;
	data->ita_gap_cv_mode = info->desc->ita_gap_cv_mode;
	data->full_power_run_time = dur;

	return 0;
}

static int pca_tfcp_is_cc(struct tadapter_device *dev, bool *cc)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);
	u32 status = 0;
	int ret;

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	ret = tc_ta_device_get_status(info->ta_dev, &status);
	if (ret < 0) {
		pr_info("get status fail(%d)\n", ret);
		return ret;
	}

	*cc = !!(status & BIT(0));
	return 0;
}

static int pca_tfcp_set_wdt(struct tadapter_device *dev, u32 ms)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	pr_info("%s\n", __func__);
	return tc_ta_device_set_wdt(info->ta_dev, ms);
}

static int pca_tfcp_enable_wdt(struct tadapter_device *dev, bool en)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	pr_info("%s\n", __func__);
	return tc_ta_device_enable_wdt(info->ta_dev, en);
}

static int pca_tfcp_send_hardreset(struct tadapter_device *dev)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	pr_info("%s: ++\n", __func__);
	tc_ta_device_enable_wdt(info->ta_dev, false);
	return tc_ta_device_set_voltage_current(info->ta_dev,
						PCA_TFCP_HARDRESET_MV,
						PCA_TFCP_HARDRESET_MA);
}

static int pca_tfcp_get_ta_fw(struct tadapter_device *dev, u8 *code, u32 length)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);
	int ret;

	if (IS_ERR_OR_NULL(info) || IS_ERR_OR_NULL(info->ta_dev))
		return -EINVAL;

	ret = tc_ta_device_get_fwcode(info->ta_dev, code, length);
	if (ret < 0) {
		pr_info("get ta fw fail(%d)\n", ret);
		return ret;
	}

	return 0;
}

static int pca_tfcp_plug_out_reset(struct tadapter_device *dev)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);

	if (IS_ERR_OR_NULL(info))
		return 0;

	pr_info("%s\n", __func__);
	pca_tfcp_exit_rfc_mode(info);
	info->is_rfc_ta = false;
	WRITE_ONCE(info->det_done, false);
	info->retry_cnt = 0;

	return 0;
}

static int pca_tfcp_get_det_done(struct tadapter_device *dev, bool *det_done)
{
	/* The class sets device drvdata before publishing the adapter. */
	struct pca_tfcp_info *info = dev_get_drvdata(&dev->dev);

	if (IS_ERR_OR_NULL(info))
		return -ENODEV;

	*det_done = READ_ONCE(info->det_done);
	return 0;
}

static int pca_tfcp_exit_protocol(struct tadapter_device *dev)
{
	struct pca_tfcp_info *info = tadapter_dev_get_drvdata(dev);

	if (IS_ERR_OR_NULL(info))
		return 0;

	pr_info("%s\n", __func__);
	pca_tfcp_exit_rfc_mode(info);
	return 0;
}

static const struct tadapter_ops pca_tfcp_ops = {
	.get_status = pca_tfcp_get_status,
	.set_cap = pca_tfcp_set_cap,
	.get_output = pca_tfcp_get_measure_cap,
	.authentication = pca_tfcp_authenticate_ta,
	.is_cc = pca_tfcp_is_cc,
	.set_wdt = pca_tfcp_set_wdt,
	.enable_wdt = pca_tfcp_enable_wdt,
	.send_hardreset = pca_tfcp_send_hardreset,
	.get_ta_fw = pca_tfcp_get_ta_fw,
	.plug_out_reset = pca_tfcp_plug_out_reset,
	.get_det_done = pca_tfcp_get_det_done,
	.exit_protocol = pca_tfcp_exit_protocol,
};

static int pca_tfcp_parse_dt(struct pca_tfcp_info *info, struct device *dev)
{
	struct device_node *np = dev->of_node;
	struct pca_tfcp_desc *desc;

	desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;

	info->desc = desc;

	if (of_property_read_string(np, "adapter_name", &info->adapter_name) < 0) {
		pr_info("%s: no tadapter name\n", __func__);
		info->adapter_name = PCA_TFCP_ADAPTER_NAME;
	}

	desc->support_cc = of_property_read_bool(np, "support_cc");
	dev_info(dev, "support_cc = %d\n", desc->support_cc);

	desc->pwr_lmt = of_property_read_bool(np, "pwr_lmt");
	desc->support_meas_cap = of_property_read_bool(np, "support_meas_cap");
	desc->support_status = of_property_read_bool(np, "support_status");

	if (of_property_read_u32(np, "vta_step", &desc->vta_step) < 0)
		dev_err(dev, "Get vta_step failed\n");
	if (of_property_read_u32(np, "ita_step", &desc->ita_step) < 0)
		dev_err(dev, "Get ita_step failed\n");
	if (of_property_read_u32(np, "ita_gap_per_vstep",
				 &desc->ita_gap_per_vstep) < 0)
		dev_err(dev, "Get ita_gap_per_vstep failed\n");
	if (of_property_read_u32(np, "ita_gap_cv_mode",
				 &desc->ita_gap_cv_mode) < 0)
		dev_err(dev, "Get ita_gap_cv_mode failed\n");
	if (of_property_read_u32(np, "retry_cnt_max",
				 &desc->retry_cnt_max) < 0) {
		desc->retry_cnt_max = PCA_TFCP_DEFAULT_RETRY;
		dev_err(dev, "Get retry_cnt_max failed, default %u\n",
			desc->retry_cnt_max);
	}

	dev_info(dev, "%s:%d %d %d %d %d %d %d\n", __func__,
		 desc->support_cc, desc->vta_step, desc->ita_step,
		 desc->ita_gap_per_vstep, desc->pwr_lmt,
		 desc->support_meas_cap, desc->support_status);

	return 0;
}

static int pca_tfcp_probe(struct platform_device *pdev)
{
	struct pca_tfcp_info *info;
	struct tadapter_properties props;
	int ret;

	dev_info(&pdev->dev, "%s(%s)\n", __func__, PCA_TFCP_DRV_VER);

	info = devm_kzalloc(&pdev->dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	info->dev = &pdev->dev;
	platform_set_drvdata(pdev, info);

	info->ta_dev = tc_ta_device_get_by_name(PCA_TFCP_TA_NAME);
	if (!info->ta_dev) {
		dev_err(&pdev->dev, "%s get tfcp dev fail\n", __func__);
		return -EPROBE_DEFER;
	}

	info->usb_control = tran_get_by_name("usb_control");
	if (IS_ERR_OR_NULL(info->usb_control)) {
		dev_err(&pdev->dev, "%s get usb_control dev fail\n", __func__);
		return -EPROBE_DEFER;
	}

	info->adapter_control = tran_get_by_name("adapter_control");
	if (IS_ERR_OR_NULL(info->adapter_control))
		pr_err("can't find adapter control dev\n");

	info->tc_charger = tran_get_by_name("tc_charger");
	if (IS_ERR_OR_NULL(info->tc_charger))
		pr_info("get tc_charger dev fail\n");

	ret = pca_tfcp_parse_dt(info, &pdev->dev);
	if (ret < 0)
		return ret;

	props.alias_name = info->adapter_name;
	info->tadapter_dev = tadapter_device_register(props.alias_name,
						      &pdev->dev, info,
						      &pca_tfcp_ops, &props);
	if (IS_ERR_OR_NULL(info->tadapter_dev)) {
		dev_err(&pdev->dev, "register tadapter fail\n");
		return -ENODEV;
	}

	tadapter_dev_set_drvdata(info->tadapter_dev, info);
	dev_info(&pdev->dev, "%s successfully\n", __func__);

	return 0;
}

static void pca_tfcp_remove(struct platform_device *pdev)
{
	struct pca_tfcp_info *info = platform_get_drvdata(pdev);

	if (info && !IS_ERR_OR_NULL(info->tadapter_dev))
		tadapter_device_unregister(info->tadapter_dev);
}

static const struct of_device_id pca_tfcp_of_match[] = {
	{ .compatible = "tc,pca_tfcp_ta" },
	{},
};
MODULE_DEVICE_TABLE(of, pca_tfcp_of_match);

static struct platform_driver pca_tfcp_driver = {
	.probe = pca_tfcp_probe,
	.remove = pca_tfcp_remove,
	.driver = {
		.name = "pca_tfcp_ta",
		.of_match_table = pca_tfcp_of_match,
	},
};
module_platform_driver(pca_tfcp_driver);

MODULE_DESCRIPTION("Transsion PCA TFCP Protocol Driver");
MODULE_LICENSE("GPL");
