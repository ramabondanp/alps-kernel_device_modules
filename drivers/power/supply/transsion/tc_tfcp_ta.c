// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023 Transsion Inc.
 *
 * TFCP fast-charge TA (travel adapter) driver, matching the X6871 stock
 * tc_tfcp_ta.ko register protocol, CRC8 framing, and HL7139A I2C bus gating.
 *
 * Register map (verified against stock tc_tfcp_ta.ko):
 *   0xa0  verinfo                 (read, 4 bytes)
 *   0xa1  fwcode                  (read, 4 bytes)
 *   0xa2  mfinfo                  (read, 8 bytes)
 *   0xa3  datecode                (read, 4 bytes)
 *   0xa4  power limit             (read, 2 bytes, 0.1 W units; 650..660 -> 68 W)
 *   0xa5  max voltage / current   (read, 4 bytes: low 16b mV, high 16b mA)
 *   0xa6  min voltage / current   (read, 4 bytes: low 16b mV, high 16b mA)
 *   0xa7  output voltage / current(read, 4 bytes: low 16b mV, high 16b mA)
 *   0xa8  status / duration / oc  (read, 4 bytes: [15:12] duration*60s, bit 29 oc_support)
 *   0xa9  temperature 1 / 2       (read, 2 bytes: low 8b temp1, high 8b temp2)
 *   0xb0  output control          (write, 1 byte, bit 0, no readback)
 *   0xb1  mode / wdt enable       (read/write, 1 byte; bit 1 = WDT enable)
 *   0xb2  target voltage / current(read/write, 4 bytes: low 16b mV, high 16b mA)
 *   0xb3  wdt timeout ms          (read/write, 2 bytes, readback verified)
 */
#include <linux/crc8.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>

#include "tc_charger_class.h"
#include "tc_common_class.h"
#include "tc_misc_intf.h"
#include "tc_ta_class.h"

#define TFCP_TA_MAX_BUF_LEN	256
#define TFCP_TA_RETRY_CNT	5
#define TFCP_TA_CRC8_POLY	0x07
#define TFCP_TA_CRC8_INIT	0x00

#define TFCP_REG_VERINFO	0xa0
#define TFCP_REG_FWCODE		0xa1
#define TFCP_REG_MFINFO		0xa2
#define TFCP_REG_DATECODE	0xa3
#define TFCP_REG_POWER_LIMIT	0xa4
#define TFCP_REG_MAX_VC		0xa5
#define TFCP_REG_MIN_VC		0xa6
#define TFCP_REG_OUTPUT_VC	0xa7
#define TFCP_REG_STATUS		0xa8
#define TFCP_REG_TEMP		0xa9
#define TFCP_REG_OUTPUT_CTRL	0xb0
#define TFCP_REG_MODE		0xb1
#define TFCP_REG_VC		0xb2
#define TFCP_REG_WDT		0xb3

#define TFCP_WDT_EN_BIT		BIT(1)
#define TFCP_OC_SUPPORT_SHIFT	29
#define TFCP_DUR_SHIFT		12
#define TFCP_DUR_MASK		0x0f

struct tfcp_ta_info {
	struct device *dev;
	struct i2c_client *client;
	struct tc_ta_classdev ta_dev;
	struct mutex io_lock;
	struct mutex suspend_lock;
	struct pinctrl *pinctrl;
	struct pinctrl_state *sclk_mode;
	struct pinctrl_state *data_gpio;
	struct tran_device *adapter_control;
	u8 crc8_table[CRC8_TABLE_SIZE];
	bool suspended;
};

static bool tfcp_ta_transfer_blocked(struct tfcp_ta_info *info)
{
	union com_propval val = { 0 };

	if (!info->adapter_control)
		info->adapter_control = tran_get_by_name("adapter_control");

	if (tc_get_alias_type() == TC_UNKNOWN)
		return true;

	if (!IS_ERR_OR_NULL(info->adapter_control)) {
		tran_dev_get_prop(info->adapter_control,
				  TRAN_PROP_ADAPTER_SWITCH_STATUS, &val);
		if (val.intval)
			return true;
	}

	return false;
}

static void tfcp_ta_gate_i2c(bool high)
{
	struct charger_device *dvchg = get_charger_by_name("primary_dvchg");

	if (IS_ERR_OR_NULL(dvchg))
		return;

	charger_dev_i2c_trans(dvchg, high);
	put_device(&dvchg->dev);
}

static int tfcp_ta_read_device(struct tfcp_ta_info *info, u8 reg, u32 len,
			       void *dest)
{
	u8 buf[TFCP_TA_MAX_BUF_LEN] = { 0 };
	u8 crc;
	int ret = -EIO, i;

	if (len == 0 || len >= TFCP_TA_MAX_BUF_LEN)
		return -EINVAL;

	if (info->suspended)
		return 0;

	pm_stay_awake(info->dev);

	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		mutex_lock(&info->suspend_lock);
		tfcp_ta_gate_i2c(true);

		if (tfcp_ta_transfer_blocked(info)) {
			ret = -EINVAL;
			goto out_unlock;
		}

		buf[0] = reg;
		buf[1] = crc8(info->crc8_table, buf, 1, TFCP_TA_CRC8_INIT);

		ret = i2c_transfer_buffer_flags(info->client, buf, 2, 0);
		if (ret < 0) {
			dev_err(info->dev, "%s ret=%d a\n", __func__, ret);
			goto retry;
		}

		usleep_range(800, 800);

		ret = i2c_transfer_buffer_flags(info->client, buf, len + 1,
						I2C_M_RD);
		if (ret < 0) {
			dev_err(info->dev, "%s ret=%d b\n", __func__, ret);
			goto retry;
		}

		crc = crc8(info->crc8_table, buf, len, TFCP_TA_CRC8_INIT);
		if (buf[len] == crc) {
			memcpy(dest, buf, len);
			ret = 0;
			goto out_unlock;
		}

		dev_err(info->dev, "%s ret=%d crc mismatch (0x%02x != 0x%02x)\n",
			__func__, ret, buf[len], crc);
		ret = -EINVAL;

retry:
		if (i == TFCP_TA_RETRY_CNT - 1) {
			dev_err(info->dev, "%s retry count exceeded\n",
				__func__);
			goto out_unlock;
		}
		udelay(20);
		tfcp_ta_gate_i2c(false);
		usleep_range(800, 800);
		mutex_unlock(&info->suspend_lock);
	}

	pm_relax(info->dev);
	return ret;

out_unlock:
	tfcp_ta_gate_i2c(false);
	usleep_range(800, 800);
	mutex_unlock(&info->suspend_lock);
	pm_relax(info->dev);
	return ret;
}

static int tfcp_ta_write_device(struct tfcp_ta_info *info, u8 reg, u32 len,
				const void *src)
{
	u8 buf[TFCP_TA_MAX_BUF_LEN] = { 0 };
	int ret = -EIO, i;

	if (len == 0 || len > TFCP_TA_MAX_BUF_LEN - 3)
		return -EINVAL;

	if (info->suspended)
		return 0;

	pm_stay_awake(info->dev);
	mutex_lock(&info->suspend_lock);
	tfcp_ta_gate_i2c(true);

	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		if (tfcp_ta_transfer_blocked(info)) {
			ret = -EINVAL;
			break;
		}

		buf[0] = reg;
		buf[1] = (u8)len;
		memcpy(&buf[2], src, len);
		buf[len + 2] = crc8(info->crc8_table, buf, len + 2,
				    TFCP_TA_CRC8_INIT);

		ret = i2c_transfer_buffer_flags(info->client, buf, len + 3, 0);
		if (ret >= 0) {
			ret = 0;
			break;
		}

		udelay(20);
		dev_err(info->dev, "%s ret=%d\n", __func__, ret);
	}

	tfcp_ta_gate_i2c(false);
	usleep_range(800, 800);
	mutex_unlock(&info->suspend_lock);
	pm_relax(info->dev);

	return ret < 0 ? ret : 0;
}

static int tfcp_ta_i2c_write8_no_rb(struct tfcp_ta_info *info, u8 reg, u8 val)
{
	int ret = -EIO, i;

	mutex_lock(&info->io_lock);
	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		ret = tfcp_ta_write_device(info, reg, 1, &val);
		if (ret >= 0)
			break;
		dev_err(info->dev, "write none read back failed, ret:%d\n",
			ret);
		udelay(20);
	}
	mutex_unlock(&info->io_lock);

	return ret;
}

static int tfcp_ta_i2c_write8(struct tfcp_ta_info *info, u8 reg, u8 val)
{
	u8 check = 0;
	int ret = -EIO, i;

	mutex_lock(&info->io_lock);
	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		ret = tfcp_ta_write_device(info, reg, 1, &val);
		if (ret < 0)
			goto retry;

		ret = tfcp_ta_read_device(info, reg, 1, &check);
		if (ret < 0)
			goto retry;

		if (check == val) {
			ret = 0;
			break;
		}
		dev_err(info->dev, "%s check fail(0x%02X,0x%02X)\n",
			__func__, val, check);
		ret = -EINVAL;
retry:
		udelay(20);
	}
	mutex_unlock(&info->io_lock);

	return ret;
}

static int tfcp_ta_i2c_write16(struct tfcp_ta_info *info, u8 reg, u16 val)
{
	u16 check = 0;
	int ret = -EIO, i;

	mutex_lock(&info->io_lock);
	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		ret = tfcp_ta_write_device(info, reg, 2, &val);
		if (ret < 0) {
			dev_err(info->dev, "%s data=%d, ret=%d aa\n",
				__func__, val, ret);
			goto retry;
		}

		ret = tfcp_ta_read_device(info, reg, 2, &check);
		if (ret < 0) {
			dev_err(info->dev, "%s data=%d, ret=%d BB\n",
				__func__, val, ret);
			goto retry;
		}

		if (check == val) {
			ret = 0;
			break;
		}
		dev_err(info->dev, "%s check fail(0x%04X,0x%04X)\n",
			__func__, val, check);
		ret = -EINVAL;
retry:
		udelay(20);
	}
	mutex_unlock(&info->io_lock);

	return ret;
}

static int tfcp_ta_i2c_write32(struct tfcp_ta_info *info, u8 reg, u32 val)
{
	u32 check = 0;
	int ret = -EIO, i;

	mutex_lock(&info->io_lock);
	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		ret = tfcp_ta_write_device(info, reg, 4, &val);
		if (ret < 0)
			goto retry;

		ret = tfcp_ta_read_device(info, reg, 4, &check);
		if (ret < 0)
			goto retry;

		if (check == val) {
			ret = 0;
			break;
		}
		dev_err(info->dev, "%s check fail(0x%08X,0x%08X)\n",
			__func__, val, check);
		ret = -EINVAL;
retry:
		udelay(20);
	}
	mutex_unlock(&info->io_lock);

	return ret;
}

static int tfcp_ta_i2c_update8(struct tfcp_ta_info *info, u8 reg, u8 val,
			       u8 mask)
{
	u8 tmp = 0, check = 0;
	int ret = -EIO, i;

	mutex_lock(&info->io_lock);
	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		ret = tfcp_ta_read_device(info, reg, 1, &tmp);
		if (ret < 0)
			goto retry;

		tmp = (tmp & ~mask) | (val & mask);

		ret = tfcp_ta_write_device(info, reg, 1, &tmp);
		if (ret < 0)
			goto retry;

		ret = tfcp_ta_read_device(info, reg, 1, &check);
		if (ret < 0)
			goto retry;

		if (check == tmp) {
			ret = 0;
			break;
		}
		dev_err(info->dev, "%s check fail(0x%02X,0x%02X)\n",
			__func__, tmp, check);
		ret = -EINVAL;
retry:
		udelay(20);
	}
	mutex_unlock(&info->io_lock);

	return ret;
}

static int tfcp_ta_i2c_set8(struct tfcp_ta_info *info, u8 reg, u8 mask)
{
	return tfcp_ta_i2c_update8(info, reg, mask, mask);
}

static int tfcp_ta_i2c_clr8(struct tfcp_ta_info *info, u8 reg, u8 mask)
{
	return tfcp_ta_i2c_update8(info, reg, 0, mask);
}

static int tfcp_ta_i2c_update32(struct tfcp_ta_info *info, u32 val, u32 mask)
{
	u32 tmp = 0, check = 0;
	int ret = -EIO, i;

	mutex_lock(&info->io_lock);
	for (i = 0; i < TFCP_TA_RETRY_CNT; i++) {
		ret = tfcp_ta_read_device(info, TFCP_REG_VC, 4, &tmp);
		if (ret < 0)
			goto retry;

		tmp = (tmp & ~mask) | (val & mask);

		ret = tfcp_ta_write_device(info, TFCP_REG_VC, 4, &tmp);
		if (ret < 0)
			goto retry;

		ret = tfcp_ta_read_device(info, TFCP_REG_VC, 4, &check);
		if (ret < 0)
			goto retry;

		if (check == tmp) {
			ret = 0;
			break;
		}
		dev_err(info->dev, "%s check fail(0x%08X,0x%08X)\n",
			__func__, tmp, check);
		ret = -EINVAL;
retry:
		udelay(20);
	}
	mutex_unlock(&info->io_lock);

	return ret;
}

static struct tfcp_ta_info *tfcp_ta_get_info(struct tc_ta_classdev *ttc)
{
	return container_of(ttc, struct tfcp_ta_info, ta_dev);
}

static int tfcp_ta_read_locked(struct tfcp_ta_info *info, u8 reg, u32 len,
			       void *buf)
{
	int ret;

	mutex_lock(&info->io_lock);
	ret = tfcp_ta_read_device(info, reg, len, buf);
	mutex_unlock(&info->io_lock);

	return ret;
}

static int tfcp_tc_ta_get_verinfo(struct tc_ta_classdev *ttc, u8 *info,
				  u32 length)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_VERINFO, 4, &val);
	if (ret < 0)
		return ret;
	memcpy(info, &val, min_t(u32, length, 4));
	dev_info(ti->dev, "%s 0x%04X\n", __func__, val);

	return 0;
}

static int tfcp_tc_ta_get_fwcode(struct tc_ta_classdev *ttc, u8 *code,
				 u32 length)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_FWCODE, 4, &val);
	if (ret < 0)
		return ret;
	memcpy(code, &val, min_t(u32, length, 4));
	dev_info(ti->dev, "%s 0x%04X\n", __func__, val);

	return 0;
}

static int tfcp_tc_ta_get_mfinfo(struct tc_ta_classdev *ttc, u8 *code,
				 u32 length)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u8 buf[8] = { 0 };
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_MFINFO, sizeof(buf), buf);
	if (ret < 0)
		return ret;
	memcpy(code, buf, min_t(u32, length, sizeof(buf)));

	return 0;
}

static int tfcp_tc_ta_get_datecode(struct tc_ta_classdev *ttc, u8 *code,
				   u32 length)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_DATECODE, 4, &val);
	if (ret < 0)
		return ret;
	memcpy(code, &val, min_t(u32, length, 4));
	dev_info(ti->dev, "%s 0x%04X\n", __func__, val);

	return 0;
}

static int tfcp_tc_ta_get_min_voltage(struct tc_ta_classdev *ttc, u32 *volt)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_MIN_VC, 4, &val);
	if (ret < 0)
		return ret;

	*volt = val & 0xffff;
	dev_info(ti->dev, "%s %d\n", __func__, *volt);

	return 0;
}

static int tfcp_tc_ta_get_max_voltage(struct tc_ta_classdev *ttc, u32 *volt)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_MAX_VC, 4, &val);
	if (ret < 0)
		return ret;

	*volt = val & 0xffff;
	dev_info(ti->dev, "%s %d\n", __func__, *volt);

	return 0;
}

static int tfcp_tc_ta_get_min_current(struct tc_ta_classdev *ttc, u32 *curr)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_MIN_VC, 4, &val);
	if (ret < 0)
		return ret;

	*curr = val >> 16;
	dev_info(ti->dev, "%s %d\n", __func__, *curr);

	return 0;
}

static int tfcp_tc_ta_get_max_current(struct tc_ta_classdev *ttc, u32 *curr)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_MAX_VC, 4, &val);
	if (ret < 0)
		return ret;

	*curr = val >> 16;
	dev_info(ti->dev, "%s %d\n", __func__, *curr);

	return 0;
}

static int tfcp_tc_ta_get_output_voltage(struct tc_ta_classdev *ttc,
					 u32 *volt)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_OUTPUT_VC, 4, &val);
	if (ret < 0)
		return ret;

	*volt = val & 0xffff;
	dev_info(ti->dev, "%s %d\n", __func__, *volt);

	return 0;
}

static int tfcp_tc_ta_get_output_current(struct tc_ta_classdev *ttc,
					 u32 *curr)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_OUTPUT_VC, 4, &val);
	if (ret < 0)
		return ret;

	*curr = val >> 16;
	dev_info(ti->dev, "%s %d\n", __func__, *curr);

	return 0;
}

static int tfcp_tc_ta_get_output_voltage_current(struct tc_ta_classdev *ttc,
						 u32 *volt, u32 *curr)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_OUTPUT_VC, 4, &val);
	if (ret < 0)
		return ret;

	*volt = val & 0xffff;
	*curr = val >> 16;
	dev_info(ti->dev, "%s %d %d\n", __func__, *volt, *curr);

	return 0;
}

static int tfcp_tc_ta_get_status(struct tc_ta_classdev *ttc, u32 *status)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_STATUS, 4, &val);
	if (ret < 0)
		return ret;

	*status = val;
	dev_info(ti->dev, "%s 0x%04X\n", __func__, val);

	return 0;
}

static int tfcp_tc_ta_get_temp1(struct tc_ta_classdev *ttc, u32 *degree)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u16 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_TEMP, 2, &val);
	if (ret < 0)
		return ret;

	*degree = val & 0xff;
	dev_info(ti->dev, "%s %d\n", __func__, *degree);

	return 0;
}

static int tfcp_tc_ta_get_temp2(struct tc_ta_classdev *ttc, u32 *degree)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u16 val = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_TEMP, 2, &val);
	if (ret < 0)
		return ret;

	*degree = (val >> 8) & 0xff;
	dev_info(ti->dev, "%s %d\n", __func__, *degree);

	return 0;
}

static int tfcp_tc_ta_set_output_control(struct tc_ta_classdev *ttc,
					 u32 control)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u8 val = control & 0x1;

	dev_info(ti->dev, "%s 0x%02X\n", __func__, val);
	return tfcp_ta_i2c_write8_no_rb(ti, TFCP_REG_OUTPUT_CTRL, val);
}

static int tfcp_tc_ta_set_mode(struct tc_ta_classdev *ttc, u32 mode)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u8 val = mode & 0xff;

	dev_info(ti->dev, "%s 0x%02X\n", __func__, val);
	return tfcp_ta_i2c_write8(ti, TFCP_REG_MODE, val);
}

static int tfcp_tc_ta_set_voltage(struct tc_ta_classdev *ttc, u32 volt)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);

	dev_info(ti->dev, "%s %d\n", __func__, volt);
	return tfcp_ta_i2c_update32(ti, volt & 0xffff, 0xffff);
}

static int tfcp_tc_ta_set_current(struct tc_ta_classdev *ttc, u32 curr)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);

	dev_info(ti->dev, "%s %d\n", __func__, curr);
	return tfcp_ta_i2c_update32(ti, curr << 16, 0xffff0000);
}

static int tfcp_tc_ta_set_voltage_current(struct tc_ta_classdev *ttc, u32 volt,
					  u32 curr)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = (curr << 16) | (volt & 0xffff);
	u8 mode = 0;
	int ret;

	dev_info(ti->dev, "%s %d %d\n", __func__, volt, curr);
	ret = tfcp_ta_i2c_write32(ti, TFCP_REG_VC, val);

	tfcp_ta_read_locked(ti, TFCP_REG_MODE, 1, &mode);
	dev_info(ti->dev, "mode = 0x%02X\n", mode);

	return ret;
}

static int tfcp_tc_ta_authentication(struct tc_ta_classdev *ttc)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);

	dev_info(ti->dev, "%s\n", __func__);
	return 0;
}

static int tfcp_tc_ta_enable_wdt(struct tc_ta_classdev *ttc, bool en)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);

	dev_info(ti->dev, "%s %d\n", __func__, en);
	return en ? tfcp_ta_i2c_set8(ti, TFCP_REG_MODE, TFCP_WDT_EN_BIT) :
		    tfcp_ta_i2c_clr8(ti, TFCP_REG_MODE, TFCP_WDT_EN_BIT);
}

static int tfcp_tc_ta_set_wdt(struct tc_ta_classdev *ttc, u32 ms)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);

	dev_info(ti->dev, "%s %d\n", __func__, ms);
	return tfcp_ta_i2c_write16(ti, TFCP_REG_WDT, (u16)ms);
}

static int tfcp_tc_ta_get_power_limit(struct tc_ta_classdev *ttc, u32 *power)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u16 raw = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_POWER_LIMIT, 2, &raw);
	if (ret < 0) {
		dev_info(ti->dev, "%s fail\n", __func__);
		return ret;
	}

	if (raw >= 650 && raw <= 660)
		*power = 68;
	else
		*power = raw / 10;

	dev_info(ti->dev, "%s %d\n", __func__, *power);
	return 0;
}

static int tfcp_tc_ta_get_max_power_duration(struct tc_ta_classdev *ttc,
					     u32 *time)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 val = 0, power = 0, dur;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_STATUS, 4, &val);
	if (ret < 0)
		return ret;

	dev_info(ti->dev, "%s 0x%04X\n", __func__, val);
	dur = (val >> TFCP_DUR_SHIFT) & TFCP_DUR_MASK;
	if (dur) {
		dev_info(ti->dev, "currently using an marked TA\n");
		*time = dur * 60;
		return 0;
	}

	ret = tfcp_tc_ta_get_power_limit(ttc, &power);
	if (ret < 0)
		return ret;

	switch (power) {
	case 25:
		*time = 1800;
		break;
	case 33:
		*time = 1200;
		break;
	case 45:
		*time = 900;
		break;
	case 68:
		*time = 300;
		break;
	case 120:
		*time = 180;
		break;
	case 180:
		*time = 60;
		break;
	default:
		*time = 300;
		break;
	}

	return 0;
}

static int tfcp_tc_ta_get_output_control_support(struct tc_ta_classdev *ttc,
						 bool *support)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);
	u32 status = 0;
	int ret;

	ret = tfcp_ta_read_locked(ti, TFCP_REG_STATUS, 4, &status);
	if (ret < 0) {
		dev_err(ti->dev, "get output control support failed:%d\n", ret);
		return ret;
	}

	dev_info(ti->dev, "get chg stat:0x%x\n", status);
	*support = !!((status >> TFCP_OC_SUPPORT_SHIFT) & 0x1);

	return 0;
}

static int tfcp_tc_ta_suspend(struct tc_ta_classdev *ttc)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);

	dev_info(ti->dev, "%s\n", __func__);
	ti->suspended = true;

	return 0;
}

static int tfcp_tc_ta_resume(struct tc_ta_classdev *ttc)
{
	struct tfcp_ta_info *ti = tfcp_ta_get_info(ttc);

	dev_info(ti->dev, "%s\n", __func__);
	ti->suspended = false;

	return 0;
}

static const struct tc_ta_device_ops tfcp_tc_ta_ops = {
	.get_verinfo = tfcp_tc_ta_get_verinfo,
	.get_fwcode = tfcp_tc_ta_get_fwcode,
	.get_mfinfo = tfcp_tc_ta_get_mfinfo,
	.get_datecode = tfcp_tc_ta_get_datecode,
	.get_min_voltage = tfcp_tc_ta_get_min_voltage,
	.get_max_voltage = tfcp_tc_ta_get_max_voltage,
	.get_min_current = tfcp_tc_ta_get_min_current,
	.get_max_current = tfcp_tc_ta_get_max_current,
	.get_output_voltage = tfcp_tc_ta_get_output_voltage,
	.get_output_current = tfcp_tc_ta_get_output_current,
	.get_status = tfcp_tc_ta_get_status,
	.get_temp1 = tfcp_tc_ta_get_temp1,
	.get_temp2 = tfcp_tc_ta_get_temp2,
	.set_output_control = tfcp_tc_ta_set_output_control,
	.set_mode = tfcp_tc_ta_set_mode,
	.set_voltage = tfcp_tc_ta_set_voltage,
	.set_current = tfcp_tc_ta_set_current,
	.suspend = tfcp_tc_ta_suspend,
	.resume = tfcp_tc_ta_resume,
	.set_voltage_current = tfcp_tc_ta_set_voltage_current,
	.get_output_voltage_current = tfcp_tc_ta_get_output_voltage_current,
	.authentication = tfcp_tc_ta_authentication,
	.enable_wdt = tfcp_tc_ta_enable_wdt,
	.set_wdt = tfcp_tc_ta_set_wdt,
	.get_power_limit = tfcp_tc_ta_get_power_limit,
	.get_max_power_duration = tfcp_tc_ta_get_max_power_duration,
	.get_output_control_support = tfcp_tc_ta_get_output_control_support,
};

static void tfcp_ta_pinctrl_init(struct tfcp_ta_info *info)
{
	info->pinctrl = devm_pinctrl_get(info->dev);
	if (IS_ERR_OR_NULL(info->pinctrl)) {
		dev_err(info->dev, "Cannot find pinctrl\n");
		return;
	}

	info->data_gpio = pinctrl_lookup_state(info->pinctrl,
					       "tfcp_i2c_sda_mode");
	if (IS_ERR_OR_NULL(info->data_gpio))
		dev_err(info->dev, "Cannot find pinctrl_i2c_data_gpio\n");
	else
		pinctrl_select_state(info->pinctrl, info->data_gpio);

	info->sclk_mode = pinctrl_lookup_state(info->pinctrl,
					       "tfcp_i2c_sclk_mode");
	if (IS_ERR_OR_NULL(info->sclk_mode))
		dev_err(info->dev, "Cannot find pinctrl_i2c_clk_gpio\n");
	else
		pinctrl_select_state(info->pinctrl, info->sclk_mode);
}

static int __maybe_unused tfcp_ta_i2c_suspend(struct device *dev)
{
	struct tfcp_ta_info *info = dev_get_drvdata(dev);

	dev_info(dev, "%s\n", __func__);
	if (info)
		mutex_lock(&info->suspend_lock);

	return 0;
}

static int __maybe_unused tfcp_ta_i2c_resume(struct device *dev)
{
	struct tfcp_ta_info *info = dev_get_drvdata(dev);

	dev_info(dev, "%s\n", __func__);
	if (info)
		mutex_unlock(&info->suspend_lock);

	return 0;
}

static SIMPLE_DEV_PM_OPS(tfcp_ta_pm_ops, tfcp_ta_i2c_suspend,
			 tfcp_ta_i2c_resume);

static int tfcp_ta_i2c_probe(struct i2c_client *client)
{
	struct tfcp_ta_info *info;
	int ret;

	dev_info(&client->dev, "%s\n", __func__);

	info = devm_kzalloc(&client->dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	info->dev = &client->dev;
	info->client = client;
	i2c_set_clientdata(client, info);

	mutex_init(&info->io_lock);
	mutex_init(&info->suspend_lock);
	crc8_populate_msb(info->crc8_table, TFCP_TA_CRC8_POLY);

	tfcp_ta_pinctrl_init(info);

	info->ta_dev.name = "tfcp_ta";
	info->ta_dev.dev = &client->dev;
	info->ta_dev.ops = &tfcp_tc_ta_ops;

	ret = devm_tc_ta_classdev_register(&client->dev, &info->ta_dev);
	if (ret < 0) {
		dev_err(&client->dev, "%s register fail(%d)\n", __func__, ret);
		return ret;
	}

	dev_info(&client->dev, "%s successfully\n", __func__);
	return 0;
}

static void tfcp_ta_i2c_remove(struct i2c_client *client)
{
	dev_info(&client->dev, "%s\n", __func__);
}

static void tfcp_ta_i2c_shutdown(struct i2c_client *client)
{
	dev_info(&client->dev, "%s\n", __func__);
}

static const struct of_device_id tfcp_ta_of_match[] = {
	{ .compatible = "tc,tfcp_ta" },
	{},
};
MODULE_DEVICE_TABLE(of, tfcp_ta_of_match);

static const struct i2c_device_id tfcp_ta_i2c_id[] = {
	{ "tfcp_ta", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, tfcp_ta_i2c_id);

static struct i2c_driver tfcp_ta_i2c_driver = {
	.driver = {
		.name = "tfcp_ta",
		.of_match_table = tfcp_ta_of_match,
		.pm = &tfcp_ta_pm_ops,
	},
	.probe = tfcp_ta_i2c_probe,
	.remove = tfcp_ta_i2c_remove,
	.shutdown = tfcp_ta_i2c_shutdown,
	.id_table = tfcp_ta_i2c_id,
};

module_i2c_driver(tfcp_ta_i2c_driver);

MODULE_DESCRIPTION("Transsion TFCP Fast Charge TA Driver");
MODULE_LICENSE("GPL");
