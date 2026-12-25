#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host regression for MGK's Python-compatible candidate and overlay code."""

from pathlib import Path
import unittest

KLEAF = Path(__file__).resolve().parents[1]
OVERLAYS = (
    "entry_level_legacy.config mtk_7.3_oot.config transsion_common.config "
    "soc/mt6895.config devices/x6871.config"
)


def fail(msg):
    raise ValueError(msg)


def run(device="x6871", platform="mt6895", variant="user", overlays=OVERLAYS, extra=None):
    # Only external inputs are modeled. GKI KUnit inventory does not select OOT labels.
    env = dict(
        load=lambda *args: None,
        kernel_version="7.3",
        fail=fail,
        get_kunit_modules_superset=lambda arch: [],
        TARGET_DEVICE=device,
        SUPPORT_PLATFORM=platform,
        KERNEL_BUILD_VARIANT=variant,
        DEFCONFIG_OVERLAYS=overlays,
    )
    for name in (
        "gki_modules_7.3.bzl", "mgk_modules.bzl", "transsion_common_modules.bzl",
        "soc/mt6895_modules.bzl", "devices/x6871_modules.bzl", "devices/registry.bzl",
        "mgk_64.bzl",
    ):
        if name == "mgk_64.bzl" and extra:
            env["DEVICE_MODULES"]["x6871"][extra] = True
        path = KLEAF / name
        exec(compile(path.read_text(), str(path), "exec"), env)
    return env


class RuntimeContract(unittest.TestCase):
    def test_x6871_all_variants(self):
        for variant in ("user", "userdebug", "eng"):
            with self.subTest(variant=variant):
                env = run(variant=variant)
                actual = set(env["mgk_64_kleaf_modules"] + env["mgk_64_kleaf_device_modules"])
                actual.update(
                    m for m, socs in env["mgk_64_kleaf_platform_modules"].items()
                    if "mt6895" in socs.split()
                )
                self.assertEqual(actual, set(env["DEVICE_MODULES"]["x6871"]))
                self.assertEqual(len(actual), 415)
                device = f"//kernel_device_modules-{env['kernel_version']}"
                self.assertIn(f"{device}/drivers/misc/mediatek/sched:trans_sched", actual)
                self.assertIn(
                    f"{device}/sound/soc/transsion/tran_audio_typec:tran_audio_typec",
                    actual,
                )
                targets = {label.split(":")[-1] for label in actual}
                self.assertTrue({"scheduler", "mtk_core_ctl", "cpufreq_sugov_ext",
                                 "videogo", "mtk_game", "mtk-vcodec-dec",
                                 "mtk-vcodec-enc"}.issubset(targets))
                self.assertTrue({"task_turbo", "vip_engine", "hiber",
                                  "mtk-vcodec-sys-api"}.issubset(targets))

    def test_wrong_package_same_basename(self):
        with self.assertRaisesRegex(ValueError, "//wrong/package:gt9916_common"):
            run(extra="//wrong/package:gt9916_common")

    def test_variant_extra_not_runtime(self):
        debug_only = "//vendor/mediatek/tests/kernel/ktf_testcase:ktf_testcase"
        with self.assertRaisesRegex(ValueError, debug_only):
            run(variant="eng", extra=debug_only)

    def test_profile_mismatches(self):
        for opts, error in (
            (dict(device="unregistered"), "Unknown TARGET_DEVICE"),
            (dict(platform="mt6789"), "clk-mt6895"),
            (dict(platform=""), "set SUPPORT_PLATFORM"),
            (dict(overlays=""), "mtk-lpm-legacy"),
        ):
            with self.subTest(opts=opts), self.assertRaisesRegex(ValueError, error):
                run(**opts)

    def test_bare_gki_metadata_load(self):
        run(device="", platform="", variant="", overlays="")


if __name__ == "__main__":
    unittest.main()
