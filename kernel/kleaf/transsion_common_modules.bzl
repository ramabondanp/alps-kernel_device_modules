# SPDX-License-Identifier: GPL-2.0-only
# Transsion common out-of-tree module targets shared across Transsion MTK devices.
# SoC targets belong in kernel/kleaf/soc/<soc>_modules.bzl and board/variant IC
# drivers belong in kernel/kleaf/devices/<device>_modules.bzl.

load("@mgk_info//:kernel_version.bzl",
     "kernel_version",
)

transsion_common_modules = {
    "//kernel_device_modules-{}/drivers/input/fingerprint:tran_fp".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/input/touchscreen/transsion/core:adaptive-ts".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/leds/tran_led:tran-led-core".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/extcon:tran_extcon_usb".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/transsion/tkv:tkv".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/transsion/tnek:tnek".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:pca_tfcp_ta".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_adapter_class".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_algorithm_class".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_ambient_temp_det".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_audio".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_auto_test".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_charger_class".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_charger_framework".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_chg_type_det".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_common_class".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_gauge".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_hvdcp20_algo".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_lcd_notify".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_misc_intf".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_otg_ctrl".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_pd_adapter".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_pd_algo".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_pe20_algo".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_pep50".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_pid_chg_algo".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_pmic".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_ta_class".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_tc30_algo".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_tcpc".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_temp_forecast".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_tfcp_ta".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_water_detect".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tran_charge_transfer".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tran_usb_ctrl".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/regulator:tran_ldo".format(kernel_version): True,
    "//kernel_device_modules-{}/sound/soc/transsion/elliptic:elliptic-ultrasound".format(kernel_version): True,
    "//kernel_device_modules-{}/sound/soc/transsion/tran_audio_control:tran_audio_control".format(kernel_version): True,
}
