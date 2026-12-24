# SPDX-License-Identifier: GPL-2.0-only
# Authoritative out-of-tree module target allowlist for Infinix GT 20 Pro (X6871 / MT6895).
# Combines transsion_common_modules, mt6895_soc_modules, and X6871 board/variant targets.

load("@mgk_info//:kernel_version.bzl",
     "kernel_version",
)
load(":kernel/kleaf/transsion_common_modules.bzl",
     "transsion_common_modules",
)
load(":kernel/kleaf/soc/mt6895_modules.bzl",
     "mt6895_soc_modules",
)

_x6871_board_modules = {
    "//kernel_device_modules-{}/drivers/media/platform/mtk-vcodec:mtk-vcodec-sys-api".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/hiber:hiber".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/task_turbo:task_turbo".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/task_turbo:vip_engine".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/sched:trans_sched".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/gpu/drm/panel:panel-rm69220-vdo-x6871".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/input/touchscreen/transsion/vendor/goodix/gt9916_common:gt9916_common".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/leds/tran_led:leds-aw22xxx".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/performance/fpsgo_v8:mtk_fpsgo_v8".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/performance/game:mtk_game".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/performance/sbe:mtk_sbe".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/misc/mediatek/performance:mtk_sbe_ioctl".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_phy_insert_det".format(kernel_version): True,
    "//kernel_device_modules-{}/drivers/power/supply:tc_port_corrosion_prevention".format(kernel_version): True,
    "//kernel_device_modules-{}/sound/soc/transsion/fs1599:snd-soc-fs1599".format(kernel_version): True,
    "//kernel_device_modules-{}/sound/soc/transsion/splitswitch:splitswitch-gpio".format(kernel_version): True,
    "//kernel_device_modules-{}/sound/soc/transsion/tran_audio_typec:tran_audio_typec".format(kernel_version): True,
}

x6871_runtime_modules = {}
x6871_runtime_modules.update(transsion_common_modules)
x6871_runtime_modules.update(mt6895_soc_modules)
x6871_runtime_modules.update(_x6871_board_modules)
