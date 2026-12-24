/* SPDX-License-Identifier: GPL-2.0 */
/*
 *
 */

//project para struct: static, config by developer
struct project_current_config_struct {
    int sysui_torch[2];//sysui torch, [0]low1 level current, [1]low2 level current
    int fac_flash;//factory mode current
    int faceid_torch;//face id current
    int torch_360;//torch_360 current
    int phonecall;//phonecall reminder current
    int torch_duty_range[2];//slide control torch current, [0]min, [1]max
};

/* Used when the device tree selects no other table */
static const struct project_current_config_struct g_project_current_config_default[3] = {
	{
		.sysui_torch = {124, 210},
		.fac_flash = 600,
		.faceid_torch = 22,
		.torch_360 = 180,
		.phonecall = 22,
		.torch_duty_range = {110, 227},
	},
	{
		.sysui_torch = {182, 182},
		.fac_flash = 235,
		.faceid_torch = 182,
		.torch_360 = 182,
		.phonecall = 182,
		.torch_duty_range = {120, 220},
	},
	{
		.sysui_torch = {15, 30},
		.fac_flash = 600,
		.faceid_torch = 22,
		.torch_360 = 180,
		.phonecall = 22,
		.torch_duty_range = {110, 227},
	},
};

/* Single flash LED, current-config-id = <1> */
static const struct project_current_config_struct g_project_current_config_single[3] = {
	{
		.sysui_torch = {115, 120},
		.fac_flash = 600,
		.faceid_torch = 22,
		.torch_360 = 120,
		.phonecall = 22,
		.torch_duty_range = {110, 227},
	},
	{
		.sysui_torch = {115, 120},
		.fac_flash = 235,
		.faceid_torch = 182,
		.torch_360 = 120,
		.phonecall = 182,
		.torch_duty_range = {120, 220},
	},
	{
		.sysui_torch = {15, 30},
		.fac_flash = 600,
		.faceid_torch = 22,
		.torch_360 = 180,
		.phonecall = 22,
		.torch_duty_range = {110, 227},
	},
};
