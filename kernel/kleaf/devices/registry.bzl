# SPDX-License-Identifier: GPL-2.0-only
# Static registry mapping TARGET_DEVICE names to their runtime module allowlists.
# Starlark forbids dynamic load(), so each supported device is registered here.

load(":kernel/kleaf/devices/x6871_modules.bzl",
     "x6871_runtime_modules",
)

DEVICE_MODULES = {
    "x6871": x6871_runtime_modules,
}
