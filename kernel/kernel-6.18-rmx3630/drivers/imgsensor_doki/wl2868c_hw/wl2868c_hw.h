/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _IMGSENSOR_HW_WL2868C_H_
#define _IMGSENSOR_HW_WL2868C_H_

#include "imgsensor_hw.h"
#include "imgsensor_common.h"
#include "wl2868c.h"

struct wl2868c_ldomap {
	enum IMGSENSOR_SENSOR_IDX sensor_index;
	enum IMGSENSOR_HW_PIN seq_type;
	enum wl2868c_select ldo_selected;
};

enum IMGSENSOR_RETURN imgsensor_hw_wl2868c_open(
	struct IMGSENSOR_HW_DEVICE **pdevice);

#endif /* _IMGSENSOR_HW_WL2868C_H_ */
