/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RMX3630_WL2868C_H_
#define _RMX3630_WL2868C_H_

#include <linux/types.h>

/* 7-bit I2C addresses for compatible 7-ch LDO PMICs */
#define WL2868C_LDO_I2C_ADDR		0x2f
#define ET5907_LDO_I2C_ADDR		(0x6a >> 1)
#define FAN53870_LDO_I2C_ADDR		(0x6a >> 1)

/* Chip revision register & expected IDs */
#define WL2868C_CHIP_REV_ADDR		0x00
#define ET5907_CHIP_REV_ADDR		0x01
#define FAN53870_CHIP_REV_ADDR		0x01

#define CAMERA_LDO_WL2868C		0x82
#define CAMERA_LDO_ET5907		0x00
#define CAMERA_LDO_FAN53870		0x01

/* Enable & output voltage base registers */
#define WL2868C_LDO_EN_ADDR		0x0e
#define ET5907_LDO_EN_ADDR		0x03
#define FAN53870_LDO_EN_ADDR		0x03

#define WL2868C_LDO1_OUT_ADDR		0x03
#define LDO1_OUT_ADDR			0x04

enum wl2868c_select {
	LDO_NONE = -1,
	LDO1 = 0,
	LDO2,
	LDO3,
	LDO4,
	LDO5,
	LDO6,
	LDO7,
	LDO8, /* GPIO-controlled WL2836D18 camera IOVDD */
	LDO_MAX
};

int wl2868c_set_ldo_enable(enum wl2868c_select ldonum, u32 voltage_mv);
int wl2868c_set_ldo_disable(enum wl2868c_select ldonum);
int fingerprint_ldo_enable(unsigned int ldo_num, unsigned int mv);
int fingerprint_ldo_disable(unsigned int ldo_num, unsigned int mv);

#endif /* _RMX3630_WL2868C_H_ */
