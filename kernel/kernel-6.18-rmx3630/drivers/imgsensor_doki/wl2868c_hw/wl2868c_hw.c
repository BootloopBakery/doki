// SPDX-License-Identifier: GPL-2.0
/*
 * WL2868C camera power-rail backend for RMX3630 (realme 10 4G / doki).
 * Lean Linux 6.18 imgsensor_hw plugin — zero OPLUS/ColorOS dependencies.
 */

#include <linux/printk.h>
#include "wl2868c_hw.h"

/* RMX3630 (doki) WL2868C LDO mapping (LDO8 = GPIO-switched WL2836D18 1.8V IOVDD) */
static const struct wl2868c_ldomap rmx3630_ldomap[] = {
	/* Rear Main 50MP (S5KJN1) */
	{ IMGSENSOR_SENSOR_IDX_MAIN,  IMGSENSOR_HW_PIN_AVDD,  LDO6 },
	{ IMGSENSOR_SENSOR_IDX_MAIN,  IMGSENSOR_HW_PIN_DVDD,  LDO2 },
	{ IMGSENSOR_SENSOR_IDX_MAIN,  IMGSENSOR_HW_PIN_DOVDD, LDO8 },
	{ IMGSENSOR_SENSOR_IDX_MAIN,  IMGSENSOR_HW_PIN_AFVDD, LDO7 },

	/* Front 16MP (OV16A1Q) */
	{ IMGSENSOR_SENSOR_IDX_SUB,   IMGSENSOR_HW_PIN_AVDD,  LDO5 },
	{ IMGSENSOR_SENSOR_IDX_SUB,   IMGSENSOR_HW_PIN_DVDD,  LDO1 },
	{ IMGSENSOR_SENSOR_IDX_SUB,   IMGSENSOR_HW_PIN_DOVDD, LDO8 },

	/* Rear Depth/Mono 2MP (OV02B1B / SC201CS) */
	{ IMGSENSOR_SENSOR_IDX_MAIN2, IMGSENSOR_HW_PIN_AVDD,  LDO5 },
	{ IMGSENSOR_SENSOR_IDX_MAIN2, IMGSENSOR_HW_PIN_DOVDD, LDO8 },
};

static u32 wl2868c_pin_state_to_mv(enum IMGSENSOR_HW_PIN_STATE state)
{
	switch (state) {
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1000: return 1000;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1050: return 1050;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1100: return 1100;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1200: return 1200;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1210: return 1210;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1220: return 1220;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1500: return 1500;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1800: return 1800;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_1804: return 1800;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_2500: return 2500;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_2800: return 2800;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_2900: return 2900;
	case IMGSENSOR_HW_PIN_STATE_LEVEL_HIGH: return 3000;
	default:
		return 0;
	}
}

static enum IMGSENSOR_RETURN wl2868c_hw_init(
	void *pinstance, struct IMGSENSOR_HW_DEVICE_COMMON *pcommon)
{
	return IMGSENSOR_RETURN_SUCCESS;
}

static enum IMGSENSOR_RETURN wl2868c_hw_set(
	void *pinstance,
	enum IMGSENSOR_SENSOR_IDX sensor_idx,
	enum IMGSENSOR_HW_PIN pin,
	enum IMGSENSOR_HW_PIN_STATE pin_state)
{
	enum wl2868c_select ldo = LDO_NONE;
	unsigned int i;
	u32 mv;

	for (i = 0; i < ARRAY_SIZE(rmx3630_ldomap); i++) {
		if (rmx3630_ldomap[i].sensor_index == sensor_idx &&
		    rmx3630_ldomap[i].seq_type == pin) {
			ldo = rmx3630_ldomap[i].ldo_selected;
			break;
		}
	}

	if (ldo < LDO1 || ldo > LDO8) {
		pr_err("wl2868c_hw: unmapped sensor=%d pin=%d\n",
		       sensor_idx, pin);
		return IMGSENSOR_RETURN_ERROR;
	}

	mv = wl2868c_pin_state_to_mv(pin_state);
	if (mv > 0) {
		if (wl2868c_set_ldo_enable(ldo, mv))
			return IMGSENSOR_RETURN_ERROR;
	} else {
		if (wl2868c_set_ldo_disable(ldo))
			return IMGSENSOR_RETURN_ERROR;
	}

	return IMGSENSOR_RETURN_SUCCESS;
}

static enum IMGSENSOR_RETURN wl2868c_hw_release(void *pinstance)
{
	return IMGSENSOR_RETURN_SUCCESS;
}

static struct IMGSENSOR_HW_DEVICE wl2868c_hw_device = {
	.init    = wl2868c_hw_init,
	.set     = wl2868c_hw_set,
	.release = wl2868c_hw_release,
	.id      = IMGSENSOR_HW_ID_WL2868C,
};

enum IMGSENSOR_RETURN imgsensor_hw_wl2868c_open(
	struct IMGSENSOR_HW_DEVICE **pdevice)
{
	*pdevice = &wl2868c_hw_device;
	return IMGSENSOR_RETURN_SUCCESS;
}
