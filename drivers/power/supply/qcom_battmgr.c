// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022, Linaro Ltd
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include <crypto/sha2.h>
#include <crypto/utils.h>
#include <linux/auxiliary_bus.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/random.h>
#include <linux/soc/qcom/pdr.h>
#include <linux/soc/qcom/pmic_glink.h>
#include <linux/math.h>
#include <linux/notifier.h>
#include <linux/suspend.h>
#include <linux/unaligned.h>
#include <linux/units.h>
#include <linux/usb/qcom_mipps.h>

#include "qcom_battmgr_mipps_keys.h"
#include "qcom_battmgr_marble_fg.h"

#define BATTMGR_CHEMISTRY_LEN	4
#define BATTMGR_STRING_LEN	128

enum qcom_battmgr_variant {
	QCOM_BATTMGR_SC8280XP,
	QCOM_BATTMGR_SM8350,
	QCOM_BATTMGR_SM8550,
	QCOM_BATTMGR_X1E80100,
};

#define BATTMGR_BAT_STATUS		0x1

#define BATTMGR_REQUEST_NOTIFICATION	0x4

#define BATTMGR_NOTIFICATION		0x7
#define NOTIF_BAT_PROPERTY		0x30
#define NOTIF_USB_PROPERTY		0x32
#define NOTIF_WLS_PROPERTY		0x34
#define NOTIF_XM_STATUS			0x50
#define NOTIF_BAT_STATUS		0x80
#define NOTIF_BAT_INFO			0x81
#define NOTIF_BAT_CHARGING_STATE	0x83

#define BATTMGR_BAT_INFO		0x9

#define BATTMGR_BAT_DISCHARGE_TIME	0xc

#define BATTMGR_BAT_CHARGE_TIME		0xd

#define BATTMGR_BAT_PROPERTY_GET	0x30
#define BATTMGR_BAT_PROPERTY_SET	0x31
#define BATT_STATUS			0
#define BATT_HEALTH			1
#define BATT_PRESENT			2
#define BATT_CHG_TYPE			3
#define BATT_CAPACITY			4
#define BATT_SOH			5
#define BATT_VOLT_OCV			6
#define BATT_VOLT_NOW			7
#define BATT_VOLT_MAX			8
#define BATT_CURR_NOW			9
#define BATT_CHG_CTRL_LIM		10
#define BATT_CHG_CTRL_LIM_MAX		11
#define BATT_TEMP			12
#define BATT_TECHNOLOGY			13
#define BATT_CHG_COUNTER		14
#define BATT_CYCLE_COUNT		15
#define BATT_CHG_FULL_DESIGN		16
#define BATT_CHG_FULL			17
#define BATT_MODEL_NAME			18
#define BATT_TTF_AVG			19
#define BATT_TTE_AVG			20
#define BATT_RESISTANCE			21
#define BATT_POWER_NOW			22
#define BATT_POWER_AVG			23
#define BATT_CHG_CTRL_EN		24
#define BATT_CHG_CTRL_START_THR		25
#define BATT_CHG_CTRL_END_THR		26

#define BATTMGR_USB_PROPERTY_GET	0x32
#define BATTMGR_USB_PROPERTY_SET	0x33
#define USB_ONLINE			0
#define USB_VOLT_NOW			1
#define USB_VOLT_MAX			2
#define USB_CURR_NOW			3
#define USB_CURR_MAX			4
#define USB_INPUT_CURR_LIMIT		5
#define USB_TYPE			6
#define USB_ADAP_TYPE			7
#define USB_MOISTURE_DET_EN		8
#define USB_MOISTURE_DET_STS		9

#define BATTMGR_WLS_PROPERTY_GET	0x34
#define BATTMGR_WLS_PROPERTY_SET	0x35
#define WLS_ONLINE			0
#define WLS_VOLT_NOW			1
#define WLS_VOLT_MAX			2
#define WLS_CURR_NOW			3
#define WLS_CURR_MAX			4
#define WLS_TYPE			5
#define WLS_BOOST_EN			6

#define BATTMGR_CHG_CTRL_LIMIT_EN	0x48
#define BATTMGR_XM_PROPERTY_GET		0x50
#define BATTMGR_XM_PROPERTY_SET		0x51

#define XIAOMI_SVID			0x2717
#define MIPPS_CHALLENGE_SIZE		16

/* Wire IDs observed on the marble ADSP, distinct from the Android kernel enum. */
#define XM_VERIFY_DIGEST		0x01
#define XM_FG_AUTHENTIC			0x03
#define XM_VERIFY_PROCESS		0x09
#define XM_VDM_CHARGER_VERSION		0x0a
#define XM_ADAPTER_ID			0x13
#define XM_ADAPTER_SVID			0x14
#define XM_PD_VERIFIED			0x15
#define XM_PDO2				0x16
#define XM_UVDM_STATE			0x17
#define XM_PUMP_MAIN_IBUS		0x1a
#define XM_PUMP_SLAVE_IBUS		0x1b
#define XM_PUMP_VBUS			0x1d

struct qcom_battmgr_xm_vdm {
	struct pmic_glink_hdr hdr;
	__le32 property;
	__le32 data[4];
};

struct qcom_battmgr_xm_digest {
	struct pmic_glink_hdr hdr;
	__le32 property;
	u8 digest[32];
	u8 slave;
	u8 reserved[3];
};

struct qcom_battmgr_xm_xfer {
	struct completion ack;
	u32 opcode;
	u32 property;
	void *data;
	size_t size;
	int status;
};

/* Firmware value for "time to full/empty unknown" */
#define BATT_TIME_UNKNOWN		0xffff

#define CHARGE_CTRL_START_THR_MIN	50
#define CHARGE_CTRL_START_THR_MAX	95
#define CHARGE_CTRL_END_THR_MIN		55
#define CHARGE_CTRL_END_THR_MAX		100
#define CHARGE_CTRL_DELTA_SOC		5

struct qcom_battmgr_enable_request {
	struct pmic_glink_hdr hdr;
	__le32 battery_id;
	__le32 power_state;
	__le32 low_capacity;
	__le32 high_capacity;
};

struct qcom_battmgr_property_request {
	struct pmic_glink_hdr hdr;
	__le32 battery;
	__le32 property;
	__le32 value;
};

struct qcom_battmgr_update_request {
	struct pmic_glink_hdr hdr;
	__le32 battery_id;
};

struct qcom_battmgr_charge_time_request {
	struct pmic_glink_hdr hdr;
	__le32 battery_id;
	__le32 percent;
	__le32 reserved;
};

struct qcom_battmgr_discharge_time_request {
	struct pmic_glink_hdr hdr;
	__le32 battery_id;
	__le32 rate; /* 0 for current rate */
	__le32 reserved;
};

struct qcom_battmgr_charge_ctrl_request {
	struct pmic_glink_hdr hdr;
	__le32 enable;
	__le32 target_soc;
	__le32 delta_soc;
};

struct qcom_battmgr_message {
	struct pmic_glink_hdr hdr;
	union {
		struct {
			__le32 property;
			__le32 value;
			__le32 result;
		} intval;
		struct {
			__le32 property;
			char model[BATTMGR_STRING_LEN];
		} strval;
		struct {
			/*
			 * 0: mWh
			 * 1: mAh
			 */
			__le32 power_unit;
			__le32 design_capacity;
			__le32 last_full_capacity;
			/*
			 * 0 nonrechargable
			 * 1 rechargable
			 */
			__le32 battery_tech;
			__le32 design_voltage; /* mV */
			__le32 capacity_low;
			__le32 capacity_warning;
			__le32 cycle_count;
			/* thousandth of percent */
			__le32 accuracy;
			__le32 max_sample_time_ms;
			__le32 min_sample_time_ms;
			__le32 max_average_interval_ms;
			__le32 min_average_interval_ms;
			/* granularity between low and warning */
			__le32 capacity_granularity1;
			/* granularity between warning and full */
			__le32 capacity_granularity2;
			/*
			 * 0: no
			 * 1: cold
			 * 2: hot
			 */
			__le32 swappable;
			__le32 capabilities;
			char model_number[BATTMGR_STRING_LEN];
			char serial_number[BATTMGR_STRING_LEN];
			char battery_type[BATTMGR_STRING_LEN];
			char oem_info[BATTMGR_STRING_LEN];
			char battery_chemistry[BATTMGR_CHEMISTRY_LEN];
			char uid[BATTMGR_STRING_LEN];
			__le32 critical_bias;
			u8 day;
			u8 month;
			__le16 year;
			__le32 battery_id;
		} info;
		struct {
			/*
			 * BIT(0) discharging
			 * BIT(1) charging
			 * BIT(2) critical low
			 */
			__le32 battery_state;
			/* mWh or mAh, based on info->power_unit */
			__le32 capacity;
			__le32 rate;
			/* mv */
			__le32 battery_voltage;
			/*
			 * BIT(0) power online
			 * BIT(1) discharging
			 * BIT(2) charging
			 * BIT(3) battery critical
			 */
			__le32 power_state;
			/*
			 * 1: AC
			 * 2: USB
			 * 3: Wireless
			 */
			__le32 charging_source;
			__le32 temperature;
		} status;
		__le32 time;
		__le32 notification;
	};
};

#define BATTMGR_CHARGING_SOURCE_AC	1
#define BATTMGR_CHARGING_SOURCE_USB	2
#define BATTMGR_CHARGING_SOURCE_WIRELESS 3

enum qcom_battmgr_unit {
	QCOM_BATTMGR_UNIT_mWh = 0,
	QCOM_BATTMGR_UNIT_mAh = 1
};

struct qcom_battmgr_info {
	bool valid;

	bool present;
	unsigned int charge_type;
	unsigned int design_capacity;
	unsigned int last_full_capacity;
	unsigned int voltage_max_design;
	unsigned int voltage_max;
	unsigned int capacity_low;
	unsigned int capacity_warning;
	unsigned int cycle_count;
	unsigned int charge_count;
	unsigned int charge_ctrl_start;
	unsigned int charge_ctrl_end;
	char model_number[BATTMGR_STRING_LEN];
	char serial_number[BATTMGR_STRING_LEN];
	char oem_info[BATTMGR_STRING_LEN];
	unsigned char technology;
	unsigned char day;
	unsigned char month;
	unsigned short year;
};

struct qcom_battmgr_status {
	unsigned int status;
	unsigned int health;
	unsigned int capacity;
	unsigned int percent;
	int current_now;
	int power_now;
	unsigned int voltage_now;
	unsigned int voltage_ocv;
	unsigned int temperature;
	unsigned int resistance;
	unsigned int soh_percent;

	unsigned int discharge_time;
	unsigned int charge_time;
};

struct qcom_battmgr_ac {
	bool online;
};

struct qcom_battmgr_usb {
	bool online;
	unsigned int voltage_now;
	unsigned int voltage_max;
	unsigned int current_now;
	unsigned int current_max;
	unsigned int current_limit;
	unsigned int usb_type;
};

struct qcom_battmgr_wireless {
	bool online;
	unsigned int voltage_now;
	unsigned int voltage_max;
	unsigned int current_now;
	unsigned int current_max;
};

struct qcom_battmgr {
	struct device *dev;
	struct pmic_glink_client *client;

	enum qcom_battmgr_variant variant;
	/*
	 * Firmware (e.g. SM8475 / cape) with BATT_CONSTANT_CURRENT inserted at
	 * id 12, shifting BATT_TEMP and all later battery property ids by one.
	 */
	bool bat_const_curr_id;

	struct power_supply *ac_psy;
	struct power_supply *bat_psy;
	struct power_supply *usb_psy;
	struct power_supply *wls_psy;

	enum qcom_battmgr_unit unit;

	int error;
	struct completion ack;

	bool service_up;
	bool stopping;

	struct qcom_battmgr_info info;
	struct qcom_battmgr_status status;
	struct qcom_battmgr_ac ac;
	struct qcom_battmgr_usb usb;
	struct qcom_battmgr_wireless wireless;

	struct work_struct enable_work;
	struct power_supply_battery_info *bat_info;

	/* The rpmsg callback can run concurrently with a request timing out. */
	spinlock_t xm_lock;
	struct qcom_battmgr_xm_xfer *xm_xfer;
	struct delayed_work fg_work;
	atomic_t fg_generation;
	int fg_work_generation;
	unsigned int fg_attempts;
	bool fg_enabled;

	struct delayed_work mipps_work;
	struct notifier_block mipps_nb;
	struct notifier_block pm_nb;
	atomic_t mipps_epoch;
	/* Only the MiPPS worker updates its connection and retry budget. */
	u64 mipps_attachment;
	int mipps_service;
	int mipps_attempts;
	unsigned long mipps_settle_until;
	bool mipps_enabled;
	bool mipps_tried_swap;
	bool mipps_kept_host;

	/*
	 * @lock is used to prevent concurrent power supply requests to the
	 * firmware, as it then stops responding.
	 */
	struct mutex lock;
};

static int qcom_battmgr_request(struct qcom_battmgr *battmgr, void *data, size_t len)
{
	unsigned long left;
	int ret;

	reinit_completion(&battmgr->ack);

	battmgr->error = 0;

	ret = pmic_glink_send(battmgr->client, data, len);
	if (ret < 0)
		return ret;

	left = wait_for_completion_timeout(&battmgr->ack, HZ);
	if (!left)
		return -ETIMEDOUT;

	return battmgr->error;
}

static int qcom_battmgr_request_property(struct qcom_battmgr *battmgr, int opcode,
					 int property, u32 value)
{
	struct qcom_battmgr_property_request request = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(opcode),
		.battery = cpu_to_le32(0),
		.property = cpu_to_le32(property),
		.value = cpu_to_le32(value),
	};

	return qcom_battmgr_request(battmgr, &request, sizeof(request));
}

static int qcom_battmgr_update_status(struct qcom_battmgr *battmgr)
{
	struct qcom_battmgr_update_request request = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(BATTMGR_BAT_STATUS),
		.battery_id = cpu_to_le32(0),
	};

	return qcom_battmgr_request(battmgr, &request, sizeof(request));
}

static int qcom_battmgr_update_info(struct qcom_battmgr *battmgr)
{
	struct qcom_battmgr_update_request request = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(BATTMGR_BAT_INFO),
		.battery_id = cpu_to_le32(0),
	};

	return qcom_battmgr_request(battmgr, &request, sizeof(request));
}

static int qcom_battmgr_update_charge_time(struct qcom_battmgr *battmgr)
{
	struct qcom_battmgr_charge_time_request request = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(BATTMGR_BAT_CHARGE_TIME),
		.battery_id = cpu_to_le32(0),
		.percent = cpu_to_le32(100),
	};

	return qcom_battmgr_request(battmgr, &request, sizeof(request));
}

static int qcom_battmgr_update_discharge_time(struct qcom_battmgr *battmgr)
{
	struct qcom_battmgr_discharge_time_request request = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(BATTMGR_BAT_DISCHARGE_TIME),
		.battery_id = cpu_to_le32(0),
		.rate = cpu_to_le32(0),
	};

	return qcom_battmgr_request(battmgr, &request, sizeof(request));
}

static const u8 sm8350_bat_prop_map[] = {
	[POWER_SUPPLY_PROP_STATUS] = BATT_STATUS,
	[POWER_SUPPLY_PROP_HEALTH] = BATT_HEALTH,
	[POWER_SUPPLY_PROP_PRESENT] = BATT_PRESENT,
	[POWER_SUPPLY_PROP_CHARGE_TYPE] = BATT_CHG_TYPE,
	[POWER_SUPPLY_PROP_CAPACITY] = BATT_CAPACITY,
	[POWER_SUPPLY_PROP_VOLTAGE_OCV] = BATT_VOLT_OCV,
	[POWER_SUPPLY_PROP_VOLTAGE_NOW] = BATT_VOLT_NOW,
	[POWER_SUPPLY_PROP_VOLTAGE_MAX] = BATT_VOLT_MAX,
	[POWER_SUPPLY_PROP_CURRENT_NOW] = BATT_CURR_NOW,
	[POWER_SUPPLY_PROP_TEMP] = BATT_TEMP,
	[POWER_SUPPLY_PROP_TECHNOLOGY] = BATT_TECHNOLOGY,
	[POWER_SUPPLY_PROP_CHARGE_COUNTER] =  BATT_CHG_COUNTER,
	[POWER_SUPPLY_PROP_CYCLE_COUNT] = BATT_CYCLE_COUNT,
	[POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN] =  BATT_CHG_FULL_DESIGN,
	[POWER_SUPPLY_PROP_CHARGE_FULL] = BATT_CHG_FULL,
	[POWER_SUPPLY_PROP_MODEL_NAME] = BATT_MODEL_NAME,
	[POWER_SUPPLY_PROP_TIME_TO_FULL_AVG] = BATT_TTF_AVG,
	[POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG] = BATT_TTE_AVG,
	[POWER_SUPPLY_PROP_INTERNAL_RESISTANCE] = BATT_RESISTANCE,
	[POWER_SUPPLY_PROP_STATE_OF_HEALTH] = BATT_SOH,
	[POWER_SUPPLY_PROP_POWER_NOW] = BATT_POWER_NOW,
	[POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD] = BATT_CHG_CTRL_START_THR,
	[POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD] = BATT_CHG_CTRL_END_THR,
};

static int qcom_battmgr_bat_sm8350_update(struct qcom_battmgr *battmgr,
					  enum power_supply_property psp)
{
	unsigned int prop;
	int ret;

	if (psp >= ARRAY_SIZE(sm8350_bat_prop_map))
		return -EINVAL;

	/*
	 * The SM8475 firmware answers BATT_POWER_NOW with a constant 10 W
	 * placeholder, so derive it from voltage and current instead.
	 */
	if (battmgr->bat_const_curr_id && psp == POWER_SUPPLY_PROP_POWER_NOW) {
		mutex_lock(&battmgr->lock);
		ret = qcom_battmgr_request_property(battmgr, BATTMGR_BAT_PROPERTY_GET,
						    BATT_VOLT_NOW, 0);
		if (!ret)
			ret = qcom_battmgr_request_property(battmgr, BATTMGR_BAT_PROPERTY_GET,
							    BATT_CURR_NOW, 0);
		if (!ret)
			battmgr->status.power_now =
				div_s64((s64)battmgr->status.voltage_now *
					battmgr->status.current_now, MICRO);
		mutex_unlock(&battmgr->lock);
		return ret;
	}

	prop = sm8350_bat_prop_map[psp];
	if (battmgr->bat_const_curr_id && prop >= BATT_TEMP)
		prop++;

	mutex_lock(&battmgr->lock);
	ret = qcom_battmgr_request_property(battmgr, BATTMGR_BAT_PROPERTY_GET, prop, 0);
	mutex_unlock(&battmgr->lock);

	return ret;
}

static int qcom_battmgr_bat_sc8280xp_update(struct qcom_battmgr *battmgr,
					    enum power_supply_property psp)
{
	int ret;

	mutex_lock(&battmgr->lock);

	if (!battmgr->info.valid) {
		ret = qcom_battmgr_update_info(battmgr);
		if (ret < 0)
			goto out_unlock;
		battmgr->info.valid = true;
	}

	ret = qcom_battmgr_update_status(battmgr);
	if (ret < 0)
		goto out_unlock;

	if (psp == POWER_SUPPLY_PROP_TIME_TO_FULL_AVG) {
		ret = qcom_battmgr_update_charge_time(battmgr);
		if (ret < 0) {
			ret = -ENODATA;
			goto out_unlock;
		}
	}

	if (psp == POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG) {
		ret = qcom_battmgr_update_discharge_time(battmgr);
		if (ret < 0) {
			ret = -ENODATA;
			goto out_unlock;
		}
	}

out_unlock:
	mutex_unlock(&battmgr->lock);
	return ret;
}

static int qcom_battmgr_bat_get_property(struct power_supply *psy,
					 enum power_supply_property psp,
					 union power_supply_propval *val)
{
	struct qcom_battmgr *battmgr = power_supply_get_drvdata(psy);
	enum qcom_battmgr_unit unit = battmgr->unit;
	int ret;

	if (psp == POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN) {
		if (!battmgr->bat_info)
			return -ENODATA;
		return power_supply_battery_info_get_prop(battmgr->bat_info, psp, val);
	}

	if (!battmgr->service_up)
		return -EAGAIN;

	if (battmgr->variant == QCOM_BATTMGR_SC8280XP ||
	    battmgr->variant == QCOM_BATTMGR_X1E80100)
		ret = qcom_battmgr_bat_sc8280xp_update(battmgr, psp);
	else
		ret = qcom_battmgr_bat_sm8350_update(battmgr, psp);
	if (ret < 0)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = battmgr->status.status;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = battmgr->info.charge_type;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = battmgr->status.health;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = battmgr->info.present;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = battmgr->info.technology;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		val->intval = battmgr->info.cycle_count;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = battmgr->info.voltage_max_design;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = battmgr->info.voltage_max;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = battmgr->status.voltage_now;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		val->intval = battmgr->status.voltage_ocv;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = battmgr->status.current_now;
		break;
	case POWER_SUPPLY_PROP_POWER_NOW:
		val->intval = battmgr->status.power_now;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (unit != QCOM_BATTMGR_UNIT_mAh)
			return -ENODATA;
		val->intval = battmgr->info.design_capacity < 100000 ?
			      battmgr->info.design_capacity * 1000 :
			      battmgr->info.design_capacity;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		if (unit != QCOM_BATTMGR_UNIT_mAh)
			return -ENODATA;
		val->intval = battmgr->info.last_full_capacity < 100000 ?
			      battmgr->info.last_full_capacity * 1000 :
			      battmgr->info.last_full_capacity;
		break;
	case POWER_SUPPLY_PROP_CHARGE_EMPTY:
		if (unit != QCOM_BATTMGR_UNIT_mAh)
			return -ENODATA;
		val->intval = battmgr->info.capacity_low < 100000 ?
			      battmgr->info.capacity_low * 1000 :
			      battmgr->info.capacity_low;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		if (unit != QCOM_BATTMGR_UNIT_mAh)
			return -ENODATA;
		val->intval = battmgr->status.capacity < 100000 ?
			      battmgr->status.capacity * 1000 :
			      battmgr->status.capacity;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = battmgr->info.charge_count < 100000 ?
			      battmgr->info.charge_count * 1000 :
			      battmgr->info.charge_count;
		break;
	case POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN:
		if (unit != QCOM_BATTMGR_UNIT_mWh)
			return -ENODATA;
		val->intval = battmgr->info.design_capacity;
		break;
	case POWER_SUPPLY_PROP_ENERGY_FULL:
		if (unit != QCOM_BATTMGR_UNIT_mWh)
			return -ENODATA;
		val->intval = battmgr->info.last_full_capacity;
		break;
	case POWER_SUPPLY_PROP_ENERGY_EMPTY:
		if (unit != QCOM_BATTMGR_UNIT_mWh)
			return -ENODATA;
		val->intval = battmgr->info.capacity_low;
		break;
	case POWER_SUPPLY_PROP_ENERGY_NOW:
		if (unit != QCOM_BATTMGR_UNIT_mWh)
			return -ENODATA;
		val->intval = battmgr->status.capacity;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (battmgr->status.percent == (unsigned int)-1)
			return -ENODATA;
		val->intval = battmgr->status.percent;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = battmgr->status.temperature;
		break;
	case POWER_SUPPLY_PROP_INTERNAL_RESISTANCE:
		val->intval = battmgr->status.resistance;
		break;
	case POWER_SUPPLY_PROP_STATE_OF_HEALTH:
		val->intval = battmgr->status.soh_percent;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG:
		if (battmgr->status.discharge_time == BATT_TIME_UNKNOWN)
			return -ENODATA;
		val->intval = battmgr->status.discharge_time;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_FULL_AVG:
		if (battmgr->status.charge_time == BATT_TIME_UNKNOWN)
			return -ENODATA;
		val->intval = battmgr->status.charge_time;
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		val->intval = battmgr->info.charge_ctrl_start;
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		val->intval = battmgr->info.charge_ctrl_end;
		break;
	case POWER_SUPPLY_PROP_MANUFACTURE_YEAR:
		val->intval = battmgr->info.year;
		break;
	case POWER_SUPPLY_PROP_MANUFACTURE_MONTH:
		val->intval = battmgr->info.month;
		break;
	case POWER_SUPPLY_PROP_MANUFACTURE_DAY:
		val->intval = battmgr->info.day;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = battmgr->info.model_number;
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = battmgr->info.oem_info;
		break;
	case POWER_SUPPLY_PROP_SERIAL_NUMBER:
		val->strval = battmgr->info.serial_number;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int qcom_battmgr_set_charge_control(struct qcom_battmgr *battmgr,
					   u32 target_soc, u32 delta_soc)
{
	struct qcom_battmgr_charge_ctrl_request request = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(BATTMGR_CHG_CTRL_LIMIT_EN),
		.enable = cpu_to_le32(1),
		.target_soc = cpu_to_le32(target_soc),
		.delta_soc = cpu_to_le32(delta_soc),
	};

	return qcom_battmgr_request(battmgr, &request, sizeof(request));
}

static int qcom_battmgr_set_charge_start_threshold(struct qcom_battmgr *battmgr, int start_soc)
{
	u32 target_soc, delta_soc;
	int ret;

	start_soc = clamp(start_soc, CHARGE_CTRL_START_THR_MIN, CHARGE_CTRL_START_THR_MAX);

	/*
	 * If the new start threshold is larger than the old end threshold,
	 * move the end threshold one step (DELTA_SOC) after the new start
	 * threshold.
	 */
	if (start_soc > battmgr->info.charge_ctrl_end) {
		target_soc = start_soc + CHARGE_CTRL_DELTA_SOC;
		target_soc = min_t(u32, target_soc, CHARGE_CTRL_END_THR_MAX);
		delta_soc = target_soc - start_soc;
		delta_soc = min_t(u32, delta_soc, CHARGE_CTRL_DELTA_SOC);
	} else {
		target_soc =  battmgr->info.charge_ctrl_end;
		delta_soc = battmgr->info.charge_ctrl_end - start_soc;
	}

	mutex_lock(&battmgr->lock);
	ret = qcom_battmgr_set_charge_control(battmgr, target_soc, delta_soc);
	mutex_unlock(&battmgr->lock);
	if (!ret) {
		battmgr->info.charge_ctrl_start = start_soc;
		battmgr->info.charge_ctrl_end = target_soc;
	}

	return 0;
}

static int qcom_battmgr_set_charge_end_threshold(struct qcom_battmgr *battmgr, int end_soc)
{
	u32 delta_soc = CHARGE_CTRL_DELTA_SOC;
	int ret;

	end_soc = clamp(end_soc, CHARGE_CTRL_END_THR_MIN, CHARGE_CTRL_END_THR_MAX);

	if (battmgr->info.charge_ctrl_start && end_soc > battmgr->info.charge_ctrl_start)
		delta_soc = end_soc - battmgr->info.charge_ctrl_start;

	mutex_lock(&battmgr->lock);
	ret = qcom_battmgr_set_charge_control(battmgr, end_soc, delta_soc);
	mutex_unlock(&battmgr->lock);
	if (!ret) {
		battmgr->info.charge_ctrl_start = end_soc - delta_soc;
		battmgr->info.charge_ctrl_end = end_soc;
	}

	return 0;
}

static int qcom_battmgr_charge_control_thresholds_init(struct qcom_battmgr *battmgr)
{
	int ret;
	u8 en, end_soc, start_soc, delta_soc;

	ret = nvmem_cell_read_u8(battmgr->dev->parent, "charge_limit_en", &en);
	if (!ret && en != 0) {
		ret = nvmem_cell_read_u8(battmgr->dev->parent, "charge_limit_end", &end_soc);
		if (ret < 0)
			return ret;

		ret = nvmem_cell_read_u8(battmgr->dev->parent, "charge_limit_delta", &delta_soc);
		if (ret < 0)
			return ret;

		if (delta_soc >= end_soc)
			return -EINVAL;

		start_soc = end_soc - delta_soc;
		end_soc = clamp(end_soc, CHARGE_CTRL_END_THR_MIN, CHARGE_CTRL_END_THR_MAX);
		start_soc = clamp(start_soc, CHARGE_CTRL_START_THR_MIN, CHARGE_CTRL_START_THR_MAX);

		battmgr->info.charge_ctrl_start = start_soc;
		battmgr->info.charge_ctrl_end = end_soc;
	}

	return 0;
}

static int qcom_battmgr_bat_is_writeable(struct power_supply *psy,
					 enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		return 1;
	default:
		return 0;
	}

	return 0;
}

static int qcom_battmgr_bat_set_property(struct power_supply *psy,
					 enum power_supply_property psp,
					 const union power_supply_propval *pval)
{
	struct qcom_battmgr *battmgr = power_supply_get_drvdata(psy);

	if (!battmgr->service_up)
		return -EAGAIN;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		return qcom_battmgr_set_charge_start_threshold(battmgr, pval->intval);
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		return qcom_battmgr_set_charge_end_threshold(battmgr, pval->intval);
	default:
		return -EINVAL;
	}

	return 0;
}

static const enum power_supply_property sc8280xp_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_EMPTY,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_ENERGY_EMPTY,
	POWER_SUPPLY_PROP_ENERGY_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_MANUFACTURE_YEAR,
	POWER_SUPPLY_PROP_MANUFACTURE_MONTH,
	POWER_SUPPLY_PROP_MANUFACTURE_DAY,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_SERIAL_NUMBER,
};

static const struct power_supply_desc sc8280xp_bat_psy_desc = {
	.name = "qcom-battmgr-bat",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = sc8280xp_bat_props,
	.num_properties = ARRAY_SIZE(sc8280xp_bat_props),
	.get_property = qcom_battmgr_bat_get_property,
};

static const enum power_supply_property x1e80100_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_EMPTY,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_ENERGY_EMPTY,
	POWER_SUPPLY_PROP_ENERGY_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_MANUFACTURE_YEAR,
	POWER_SUPPLY_PROP_MANUFACTURE_MONTH,
	POWER_SUPPLY_PROP_MANUFACTURE_DAY,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_SERIAL_NUMBER,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
};

static const struct power_supply_desc x1e80100_bat_psy_desc = {
	.name = "qcom-battmgr-bat",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = x1e80100_bat_props,
	.num_properties = ARRAY_SIZE(x1e80100_bat_props),
	.get_property = qcom_battmgr_bat_get_property,
	.set_property = qcom_battmgr_bat_set_property,
	.property_is_writeable = qcom_battmgr_bat_is_writeable,
};

static const enum power_supply_property sm8350_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG,
	POWER_SUPPLY_PROP_INTERNAL_RESISTANCE,
	POWER_SUPPLY_PROP_STATE_OF_HEALTH,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
};

static const struct power_supply_desc sm8350_bat_psy_desc = {
	.name = "qcom-battmgr-bat",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = sm8350_bat_props,
	.num_properties = ARRAY_SIZE(sm8350_bat_props),
	.get_property = qcom_battmgr_bat_get_property,
};

static const enum power_supply_property sm8550_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG,
	POWER_SUPPLY_PROP_INTERNAL_RESISTANCE,
	POWER_SUPPLY_PROP_STATE_OF_HEALTH,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
};

static const struct power_supply_desc sm8550_bat_psy_desc = {
	.name = "qcom-battmgr-bat",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = sm8550_bat_props,
	.num_properties = ARRAY_SIZE(sm8550_bat_props),
	.get_property = qcom_battmgr_bat_get_property,
	.set_property = qcom_battmgr_bat_set_property,
	.property_is_writeable = qcom_battmgr_bat_is_writeable,
};

static int qcom_battmgr_ac_get_property(struct power_supply *psy,
					enum power_supply_property psp,
					union power_supply_propval *val)
{
	struct qcom_battmgr *battmgr = power_supply_get_drvdata(psy);
	int ret;

	if (!battmgr->service_up)
		return -EAGAIN;

	ret = qcom_battmgr_bat_sc8280xp_update(battmgr, psp);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = battmgr->ac.online;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const enum power_supply_property sc8280xp_ac_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static const struct power_supply_desc sc8280xp_ac_psy_desc = {
	.name = "qcom-battmgr-ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = sc8280xp_ac_props,
	.num_properties = ARRAY_SIZE(sc8280xp_ac_props),
	.get_property = qcom_battmgr_ac_get_property,
};

static const u8 sm8350_usb_prop_map[] = {
	[POWER_SUPPLY_PROP_ONLINE] = USB_ONLINE,
	[POWER_SUPPLY_PROP_VOLTAGE_NOW] = USB_VOLT_NOW,
	[POWER_SUPPLY_PROP_VOLTAGE_MAX] = USB_VOLT_MAX,
	[POWER_SUPPLY_PROP_CURRENT_NOW] = USB_CURR_NOW,
	[POWER_SUPPLY_PROP_CURRENT_MAX] = USB_CURR_MAX,
	[POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT] = USB_INPUT_CURR_LIMIT,
	[POWER_SUPPLY_PROP_USB_TYPE] = USB_ADAP_TYPE,
};

static int qcom_battmgr_usb_sm8350_update(struct qcom_battmgr *battmgr,
					  enum power_supply_property psp)
{
	unsigned int prop;
	int ret;

	if (psp >= ARRAY_SIZE(sm8350_usb_prop_map))
		return -EINVAL;

	prop = sm8350_usb_prop_map[psp];

	mutex_lock(&battmgr->lock);
	ret = qcom_battmgr_request_property(battmgr, BATTMGR_USB_PROPERTY_GET, prop, 0);
	mutex_unlock(&battmgr->lock);

	return ret;
}

static int qcom_battmgr_usb_get_property(struct power_supply *psy,
					 enum power_supply_property psp,
					 union power_supply_propval *val)
{
	struct qcom_battmgr *battmgr = power_supply_get_drvdata(psy);
	int ret;

	if (!battmgr->service_up)
		return -EAGAIN;

	if (battmgr->variant == QCOM_BATTMGR_SC8280XP ||
	    battmgr->variant == QCOM_BATTMGR_X1E80100)
		ret = qcom_battmgr_bat_sc8280xp_update(battmgr, psp);
	else
		ret = qcom_battmgr_usb_sm8350_update(battmgr, psp);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = battmgr->usb.online;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = battmgr->usb.voltage_now;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = battmgr->usb.voltage_max;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = battmgr->usb.current_now;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = battmgr->usb.current_max;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = battmgr->usb.current_limit;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = battmgr->usb.usb_type;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const enum power_supply_property sc8280xp_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static const struct power_supply_desc sc8280xp_usb_psy_desc = {
	.name = "qcom-battmgr-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = sc8280xp_usb_props,
	.num_properties = ARRAY_SIZE(sc8280xp_usb_props),
	.get_property = qcom_battmgr_usb_get_property,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP)     |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP)     |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP)     |
		     BIT(POWER_SUPPLY_USB_TYPE_ACA)     |
		     BIT(POWER_SUPPLY_USB_TYPE_C)       |
		     BIT(POWER_SUPPLY_USB_TYPE_PD)      |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_DRP)  |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_PPS)  |
		     BIT(POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID),
};

static const enum power_supply_property sm8350_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static const struct power_supply_desc sm8350_usb_psy_desc = {
	.name = "qcom-battmgr-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = sm8350_usb_props,
	.num_properties = ARRAY_SIZE(sm8350_usb_props),
	.get_property = qcom_battmgr_usb_get_property,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP)     |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP)     |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP)     |
		     BIT(POWER_SUPPLY_USB_TYPE_ACA)     |
		     BIT(POWER_SUPPLY_USB_TYPE_C)       |
		     BIT(POWER_SUPPLY_USB_TYPE_PD)      |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_DRP)  |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_PPS)  |
		     BIT(POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID),
};

static const u8 sm8350_wls_prop_map[] = {
	[POWER_SUPPLY_PROP_ONLINE] = WLS_ONLINE,
	[POWER_SUPPLY_PROP_VOLTAGE_NOW] = WLS_VOLT_NOW,
	[POWER_SUPPLY_PROP_VOLTAGE_MAX] = WLS_VOLT_MAX,
	[POWER_SUPPLY_PROP_CURRENT_NOW] = WLS_CURR_NOW,
	[POWER_SUPPLY_PROP_CURRENT_MAX] = WLS_CURR_MAX,
};

static int qcom_battmgr_wls_sm8350_update(struct qcom_battmgr *battmgr,
					  enum power_supply_property psp)
{
	unsigned int prop;
	int ret;

	if (psp >= ARRAY_SIZE(sm8350_wls_prop_map))
		return -EINVAL;

	prop = sm8350_wls_prop_map[psp];

	mutex_lock(&battmgr->lock);
	ret = qcom_battmgr_request_property(battmgr, BATTMGR_WLS_PROPERTY_GET, prop, 0);
	mutex_unlock(&battmgr->lock);

	return ret;
}

static int qcom_battmgr_wls_get_property(struct power_supply *psy,
					 enum power_supply_property psp,
					 union power_supply_propval *val)
{
	struct qcom_battmgr *battmgr = power_supply_get_drvdata(psy);
	int ret;

	if (!battmgr->service_up)
		return -EAGAIN;

	if (battmgr->variant == QCOM_BATTMGR_SC8280XP ||
	    battmgr->variant == QCOM_BATTMGR_X1E80100)
		ret = qcom_battmgr_bat_sc8280xp_update(battmgr, psp);
	else
		ret = qcom_battmgr_wls_sm8350_update(battmgr, psp);
	if (ret < 0)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = battmgr->wireless.online;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = battmgr->wireless.voltage_now;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = battmgr->wireless.voltage_max;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = battmgr->wireless.current_now;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = battmgr->wireless.current_max;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const enum power_supply_property sc8280xp_wls_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static const struct power_supply_desc sc8280xp_wls_psy_desc = {
	.name = "qcom-battmgr-wls",
	.type = POWER_SUPPLY_TYPE_WIRELESS,
	.properties = sc8280xp_wls_props,
	.num_properties = ARRAY_SIZE(sc8280xp_wls_props),
	.get_property = qcom_battmgr_wls_get_property,
};

static const enum power_supply_property sm8350_wls_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static const struct power_supply_desc sm8350_wls_psy_desc = {
	.name = "qcom-battmgr-wls",
	.type = POWER_SUPPLY_TYPE_WIRELESS,
	.properties = sm8350_wls_props,
	.num_properties = ARRAY_SIZE(sm8350_wls_props),
	.get_property = qcom_battmgr_wls_get_property,
};

static void mipps_queue(struct qcom_battmgr *bm, unsigned long delay);
static void marble_fg_queue(struct qcom_battmgr *bm, unsigned long delay);

static void marble_fg_new_session(struct qcom_battmgr *bm)
{
	if (READ_ONCE(bm->fg_enabled)) {
		atomic_inc(&bm->fg_generation);
		marble_fg_queue(bm, msecs_to_jiffies(500));
	}
}

static void qcom_battmgr_notification(struct qcom_battmgr *battmgr,
				      const struct qcom_battmgr_message *msg,
				      int len)
{
	size_t payload_len = len - sizeof(struct pmic_glink_hdr);
	unsigned int notification;

	if (payload_len != sizeof(msg->notification)) {
		dev_warn(battmgr->dev, "ignoring notification with invalid length\n");
		return;
	}

	notification = le32_to_cpu(msg->notification);
	notification &= 0xff;
	switch (notification) {
	case NOTIF_BAT_INFO:
		battmgr->info.valid = false;
		marble_fg_new_session(battmgr);
		fallthrough;
	case NOTIF_BAT_STATUS:
	case NOTIF_BAT_PROPERTY:
	case NOTIF_BAT_CHARGING_STATE:
		power_supply_changed(battmgr->bat_psy);
		break;
	case NOTIF_USB_PROPERTY:
		marble_fg_queue(battmgr, msecs_to_jiffies(500));
		mipps_queue(battmgr, msecs_to_jiffies(250));
		power_supply_changed(battmgr->usb_psy);
		break;
	case NOTIF_WLS_PROPERTY:
		power_supply_changed(battmgr->wls_psy);
		break;
	case NOTIF_XM_STATUS:
		/* Adapter UVDM state is queried by the authentication client. */
		break;
	default:
		dev_err(battmgr->dev, "unknown notification: %#x\n", notification);
		break;
	}
}

static void qcom_battmgr_sc8280xp_strcpy(char *dest, const char *src)
{
	size_t len = src[0];

	/* Some firmware versions return Pascal-style strings */
	if (len < BATTMGR_STRING_LEN && len == strnlen(src + 1, BATTMGR_STRING_LEN - 1)) {
		memcpy(dest, src + 1, len);
		dest[len] = '\0';
	} else {
		strscpy(dest, src, BATTMGR_STRING_LEN);
	}
}

static unsigned int qcom_battmgr_sc8280xp_parse_technology(const char *chemistry)
{
	if ((!strncmp(chemistry, "LIO", 3)) ||
	    (!strncmp(chemistry, "OOI", 3)))
		return POWER_SUPPLY_TECHNOLOGY_LION;
	if (!strncmp(chemistry, "LIP", 3) ||
	    !strncmp(chemistry, "LiP", 3))
		return POWER_SUPPLY_TECHNOLOGY_LIPO;

	pr_err("Unknown battery technology '%s'\n", chemistry);
	return POWER_SUPPLY_TECHNOLOGY_UNKNOWN;
}

static unsigned int qcom_battmgr_sc8280xp_convert_temp(unsigned int temperature)
{
	return DIV_ROUND_CLOSEST(temperature, 10);
}

/*
 * The charger supplies' online state comes from the battery status response,
 * and the firmware sends no notification of its own when it changes, so
 * announce the change here. A supply that is not registered yet announces its
 * state when it is.
 */
static void qcom_battmgr_sc8280xp_set_online(struct power_supply *psy,
					     bool *online, bool value)
{
	if (*online == value)
		return;

	*online = value;
	if (psy)
		power_supply_changed(psy);
}

static void qcom_battmgr_sc8280xp_callback(struct qcom_battmgr *battmgr,
					   const struct qcom_battmgr_message *resp,
					   size_t len)
{
	unsigned int opcode = le32_to_cpu(resp->hdr.opcode);
	unsigned int power_state;
	unsigned int source;
	unsigned int state;
	size_t payload_len = len - sizeof(struct pmic_glink_hdr);

	if (payload_len < sizeof(__le32)) {
		dev_warn(battmgr->dev, "invalid payload length for %#x: %zd\n",
			 opcode, len);
		return;
	}

	switch (opcode) {
	case BATTMGR_REQUEST_NOTIFICATION:
		battmgr->error = 0;
		break;
	case BATTMGR_BAT_INFO:
		/* some firmware versions report an extra __le32 at the end of the payload */
		if (payload_len != sizeof(resp->info) &&
		    payload_len != (sizeof(resp->info) + sizeof(__le32))) {
			dev_warn(battmgr->dev,
				 "invalid payload length for battery information request: %zd\n",
				 payload_len);
			battmgr->error = -ENODATA;
			return;
		}

		battmgr->unit = le32_to_cpu(resp->info.power_unit);

		battmgr->info.present = true;
		battmgr->info.design_capacity = le32_to_cpu(resp->info.design_capacity) * 1000;
		battmgr->info.last_full_capacity = le32_to_cpu(resp->info.last_full_capacity) * 1000;
		battmgr->info.voltage_max_design = le32_to_cpu(resp->info.design_voltage) * 1000;
		battmgr->info.capacity_low = le32_to_cpu(resp->info.capacity_low) * 1000;
		battmgr->info.cycle_count = le32_to_cpu(resp->info.cycle_count);
		qcom_battmgr_sc8280xp_strcpy(battmgr->info.model_number, resp->info.model_number);
		qcom_battmgr_sc8280xp_strcpy(battmgr->info.serial_number, resp->info.serial_number);
		battmgr->info.technology = qcom_battmgr_sc8280xp_parse_technology(resp->info.battery_chemistry);
		qcom_battmgr_sc8280xp_strcpy(battmgr->info.oem_info, resp->info.oem_info);
		battmgr->info.day = resp->info.day;
		battmgr->info.month = resp->info.month;
		battmgr->info.year = le16_to_cpu(resp->info.year);
		break;
	case BATTMGR_BAT_STATUS:
		if (payload_len != sizeof(resp->status)) {
			dev_warn(battmgr->dev,
				 "invalid payload length for battery status request: %zd\n",
				 payload_len);
			battmgr->error = -ENODATA;
			return;
		}

		battmgr->status.capacity = le32_to_cpu(resp->status.capacity) * 1000;
		battmgr->status.power_now = le32_to_cpu(resp->status.rate) * 1000;
		battmgr->status.voltage_now = le32_to_cpu(resp->status.battery_voltage) * 1000;
		battmgr->status.temperature = qcom_battmgr_sc8280xp_convert_temp(le32_to_cpu(resp->status.temperature));

		state = le32_to_cpu(resp->status.battery_state);
		power_state = le32_to_cpu(resp->status.power_state);
		if (state & BIT(0))
			battmgr->status.status = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (state & BIT(1))
			battmgr->status.status = POWER_SUPPLY_STATUS_CHARGING;
		else if ((power_state & BIT(0)) &&
			 battmgr->info.last_full_capacity &&
			 battmgr->status.capacity >= battmgr->info.last_full_capacity)
			battmgr->status.status = POWER_SUPPLY_STATUS_FULL;
		else
			battmgr->status.status = POWER_SUPPLY_STATUS_NOT_CHARGING;

		source = le32_to_cpu(resp->status.charging_source);
		qcom_battmgr_sc8280xp_set_online(battmgr->ac_psy, &battmgr->ac.online,
						 source == BATTMGR_CHARGING_SOURCE_AC);
		qcom_battmgr_sc8280xp_set_online(battmgr->usb_psy, &battmgr->usb.online,
						 source == BATTMGR_CHARGING_SOURCE_USB);
		qcom_battmgr_sc8280xp_set_online(battmgr->wls_psy, &battmgr->wireless.online,
						 source == BATTMGR_CHARGING_SOURCE_WIRELESS);
		if (battmgr->info.last_full_capacity != 0) {
			/*
			 * 100 * battmgr->status.capacity can overflow a 32bit
			 * unsigned integer. FW readings are in m{W/A}h, which
			 * are multiplied by 1000 converting them to u{W/A}h,
			 * the format the power_supply API expects.
			 * To avoid overflow use the original value for dividend
			 * and convert the divider back to m{W/A}h, which can be
			 * done without any loss of precision.
			 */
			battmgr->status.percent =
				(100 * le32_to_cpu(resp->status.capacity)) /
				(battmgr->info.last_full_capacity / 1000);
		} else {
			/*
			 * Let the sysfs handler know no data is available at
			 * this time.
			 */
			battmgr->status.percent = (unsigned int)-1;
		}
		break;
	case BATTMGR_BAT_DISCHARGE_TIME:
		battmgr->status.discharge_time = le32_to_cpu(resp->time);
		break;
	case BATTMGR_BAT_CHARGE_TIME:
		battmgr->status.charge_time = le32_to_cpu(resp->time);
		break;
	case BATTMGR_CHG_CTRL_LIMIT_EN:
		battmgr->error = 0;
		break;
	default:
		dev_warn(battmgr->dev, "unknown message %#x\n", opcode);
		break;
	}

	complete(&battmgr->ack);
}

static void qcom_battmgr_sm8350_callback(struct qcom_battmgr *battmgr,
					 const struct qcom_battmgr_message *resp,
					 size_t len)
{
	unsigned int property;
	unsigned int opcode = le32_to_cpu(resp->hdr.opcode);
	size_t payload_len = len - sizeof(struct pmic_glink_hdr);
	unsigned int val;

	if (payload_len < sizeof(__le32)) {
		dev_warn(battmgr->dev, "invalid payload length for %#x: %zd\n",
			 opcode, len);
		return;
	}

	switch (opcode) {
	case BATTMGR_BAT_PROPERTY_GET:
		property = le32_to_cpu(resp->intval.property);
		if (battmgr->bat_const_curr_id && property >= BATT_TEMP) {
			if (property == BATT_TEMP) {
				/* BATT_CONSTANT_CURRENT, never requested */
				battmgr->error = -ENODATA;
				goto out_complete;
			}
			property--;
		}
		if (property == BATT_MODEL_NAME) {
			if (payload_len != sizeof(resp->strval)) {
				dev_warn(battmgr->dev,
					 "invalid payload length for BATT_MODEL_NAME request: %zd\n",
					 payload_len);
				battmgr->error = -ENODATA;
				return;
			}
		} else {
			if (payload_len != sizeof(resp->intval)) {
				dev_warn(battmgr->dev,
					 "invalid payload length for %#x request: %zd\n",
					 property, payload_len);
				battmgr->error = -ENODATA;
				return;
			}

			battmgr->error = le32_to_cpu(resp->intval.result);
			if (battmgr->error)
				goto out_complete;
		}

		switch (property) {
		case BATT_STATUS:
			battmgr->status.status = le32_to_cpu(resp->intval.value);
			break;
		case BATT_HEALTH:
			battmgr->status.health = le32_to_cpu(resp->intval.value);
			break;
		case BATT_PRESENT:
			if (!!battmgr->info.present != !!resp->intval.value)
				marble_fg_new_session(battmgr);
			battmgr->info.present = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CHG_TYPE:
			battmgr->info.charge_type = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CAPACITY:
			battmgr->status.percent = le32_to_cpu(resp->intval.value) / 100;
			break;
		case BATT_SOH:
			battmgr->status.soh_percent = le32_to_cpu(resp->intval.value);
			break;
		case BATT_VOLT_OCV:
			battmgr->status.voltage_ocv = le32_to_cpu(resp->intval.value);
			break;
		case BATT_VOLT_NOW:
			battmgr->status.voltage_now = le32_to_cpu(resp->intval.value);
			break;
		case BATT_VOLT_MAX:
			battmgr->info.voltage_max = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CURR_NOW:
			battmgr->status.current_now = le32_to_cpu(resp->intval.value);
			/* This firmware reports charging current as negative */
			if (battmgr->bat_const_curr_id)
				battmgr->status.current_now = -battmgr->status.current_now;
			break;
		case BATT_TEMP:
			val = le32_to_cpu(resp->intval.value);
			battmgr->status.temperature = DIV_ROUND_CLOSEST(val, 10);
			break;
		case BATT_TECHNOLOGY:
			battmgr->info.technology = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CHG_COUNTER:
			battmgr->info.charge_count = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CYCLE_COUNT:
			battmgr->info.cycle_count = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CHG_FULL_DESIGN:
			battmgr->info.design_capacity = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CHG_FULL:
			battmgr->info.last_full_capacity = le32_to_cpu(resp->intval.value);
			break;
		case BATT_MODEL_NAME:
			strscpy(battmgr->info.model_number, resp->strval.model, BATTMGR_STRING_LEN);
			break;
		case BATT_TTF_AVG:
			battmgr->status.charge_time = le32_to_cpu(resp->intval.value);
			break;
		case BATT_TTE_AVG:
			battmgr->status.discharge_time = le32_to_cpu(resp->intval.value);
			break;
		case BATT_RESISTANCE:
			battmgr->status.resistance = le32_to_cpu(resp->intval.value);
			break;
		case BATT_POWER_NOW:
			battmgr->status.power_now = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CHG_CTRL_START_THR:
			battmgr->info.charge_ctrl_start = le32_to_cpu(resp->intval.value);
			break;
		case BATT_CHG_CTRL_END_THR:
			battmgr->info.charge_ctrl_end = le32_to_cpu(resp->intval.value);
			break;
		default:
			dev_warn(battmgr->dev, "unknown property %#x\n", property);
			break;
		}
		break;
	case BATTMGR_USB_PROPERTY_GET:
		property = le32_to_cpu(resp->intval.property);
		if (payload_len != sizeof(resp->intval)) {
			dev_warn(battmgr->dev,
				 "invalid payload length for %#x request: %zd\n",
				 property, payload_len);
			battmgr->error = -ENODATA;
			return;
		}

		battmgr->error = le32_to_cpu(resp->intval.result);
		if (battmgr->error)
			goto out_complete;

		switch (property) {
		case USB_ONLINE:
			if (!!battmgr->usb.online != !!resp->intval.value)
				marble_fg_new_session(battmgr);
			battmgr->usb.online = le32_to_cpu(resp->intval.value);
			break;
		case USB_VOLT_NOW:
			battmgr->usb.voltage_now = le32_to_cpu(resp->intval.value);
			break;
		case USB_VOLT_MAX:
			battmgr->usb.voltage_max = le32_to_cpu(resp->intval.value);
			break;
		case USB_CURR_NOW:
			battmgr->usb.current_now = le32_to_cpu(resp->intval.value);
			break;
		case USB_CURR_MAX:
			battmgr->usb.current_max = le32_to_cpu(resp->intval.value);
			break;
		case USB_INPUT_CURR_LIMIT:
			battmgr->usb.current_limit = le32_to_cpu(resp->intval.value);
			break;
		case USB_ADAP_TYPE:
			battmgr->usb.usb_type = le32_to_cpu(resp->intval.value);
			break;
		default:
			dev_warn(battmgr->dev, "unknown property %#x\n", property);
			break;
		}
		break;
	case BATTMGR_WLS_PROPERTY_GET:
		property = le32_to_cpu(resp->intval.property);
		if (payload_len != sizeof(resp->intval)) {
			dev_warn(battmgr->dev,
				 "invalid payload length for %#x request: %zd\n",
				 property, payload_len);
			battmgr->error = -ENODATA;
			return;
		}

		battmgr->error = le32_to_cpu(resp->intval.result);
		if (battmgr->error)
			goto out_complete;

		switch (property) {
		case WLS_ONLINE:
			battmgr->wireless.online = le32_to_cpu(resp->intval.value);
			break;
		case WLS_VOLT_NOW:
			battmgr->wireless.voltage_now = le32_to_cpu(resp->intval.value);
			break;
		case WLS_VOLT_MAX:
			battmgr->wireless.voltage_max = le32_to_cpu(resp->intval.value);
			break;
		case WLS_CURR_NOW:
			battmgr->wireless.current_now = le32_to_cpu(resp->intval.value);
			break;
		case WLS_CURR_MAX:
			battmgr->wireless.current_max = le32_to_cpu(resp->intval.value);
			break;
		default:
			dev_warn(battmgr->dev, "unknown property %#x\n", property);
			break;
		}
		break;
	case BATTMGR_REQUEST_NOTIFICATION:
	case BATTMGR_CHG_CTRL_LIMIT_EN:
		battmgr->error = 0;
		break;
	default:
		dev_warn(battmgr->dev, "unknown message %#x\n", opcode);
		break;
	}

out_complete:
	complete(&battmgr->ack);
}

struct marble_fg_guard {
	struct qcom_battmgr *bm;
	int generation;
	ktime_t deadline;
};

static bool marble_fg_valid(const void *context)
{
	const struct marble_fg_guard *guard = context;

	return READ_ONCE(guard->bm->fg_enabled) && READ_ONCE(guard->bm->service_up) &&
	       guard->generation == atomic_read(&guard->bm->fg_generation) &&
	       ktime_before(ktime_get_boottime(), guard->deadline);
}

/* The battery-manager mutex serializes all firmware requests. */
static int qcom_battmgr_xm_session_request(struct qcom_battmgr *battmgr, u32 opcode, u32 prop,
					   void *data, size_t size,
					   const struct marble_fg_guard *guard)
{
	union {
		struct pmic_glink_hdr hdr;
		struct qcom_battmgr_property_request scalar;
		struct qcom_battmgr_xm_vdm vdm;
		struct qcom_battmgr_xm_digest fg;
	} req;
	struct qcom_battmgr_xm_xfer xfer = {
		.opcode = opcode, .property = prop, .data = data, .size = size,
	};
	unsigned long flags;
	size_t len;
	void *payload;
	int ret;

	lockdep_assert_held(&battmgr->lock);
	memset(&req, 0, sizeof(req));
	req.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR);
	req.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP);
	req.hdr.opcode = cpu_to_le32(opcode);
	switch (size) {
	case sizeof(req.scalar.value):
		req.scalar.property = cpu_to_le32(prop);
		payload = &req.scalar.value;
		len = sizeof(req.scalar);
		break;
	case sizeof(req.vdm.data):
		req.vdm.property = cpu_to_le32(prop);
		payload = req.vdm.data;
		len = sizeof(req.vdm);
		break;
	case sizeof(req.fg.digest):
		req.fg.property = cpu_to_le32(prop);
		payload = req.fg.digest;
		len = sizeof(req.fg);
		break;
	default:
		return -EINVAL;
	}
	if (opcode == BATTMGR_XM_PROPERTY_SET)
		memcpy(payload, data, size);

	init_completion(&xfer.ack);
	spin_lock_irqsave(&battmgr->xm_lock, flags);
	if (!READ_ONCE(battmgr->service_up)) {
		spin_unlock_irqrestore(&battmgr->xm_lock, flags);
		return -EAGAIN;
	}
	battmgr->xm_xfer = &xfer;
	spin_unlock_irqrestore(&battmgr->xm_lock, flags);

	if (guard)
		ret = pmic_glink_send_if(battmgr->client, &req, len, marble_fg_valid, guard);
	else
		ret = pmic_glink_send(battmgr->client, &req, len);
	if (!ret && !wait_for_completion_timeout(&xfer.ack, HZ))
		ret = -ETIMEDOUT;

	spin_lock_irqsave(&battmgr->xm_lock, flags);
	battmgr->xm_xfer = NULL;
	if (!ret)
		ret = xfer.status;
	spin_unlock_irqrestore(&battmgr->xm_lock, flags);
	if (!ret && guard && !marble_fg_valid(guard))
		ret = -ESTALE;
	return ret;
}

static int qcom_battmgr_xm_request(struct qcom_battmgr *battmgr, u32 opcode, u32 prop,
				   void *data, size_t size)
{
	return qcom_battmgr_xm_session_request(battmgr, opcode, prop, data, size, NULL);
}

/* 0x50 also carries unsolicited charger logs. Only acknowledge the outstanding RPC. */
static void qcom_battmgr_xm_response(struct qcom_battmgr *battmgr,
				     const struct qcom_battmgr_message *msg, size_t len)
{
	const struct qcom_battmgr_xm_vdm *vdm = (const void *)msg;
	const struct qcom_battmgr_xm_digest *fg = (const void *)msg;
	struct qcom_battmgr_xm_xfer *xfer;
	size_t payload = len - sizeof(msg->hdr);
	unsigned long flags;

	if (le32_to_cpu(msg->hdr.type) != PMIC_GLINK_REQ_RESP ||
	    payload < sizeof(msg->intval.property))
		return;

	spin_lock_irqsave(&battmgr->xm_lock, flags);
	xfer = battmgr->xm_xfer;
	if (!xfer || xfer->opcode != le32_to_cpu(msg->hdr.opcode) ||
	    xfer->property != le32_to_cpu(msg->intval.property))
		goto out;

	if (xfer->size == sizeof(fg->digest) && len == sizeof(*fg) && !fg->slave) {
		if (xfer->opcode == BATTMGR_XM_PROPERTY_GET)
			memcpy(xfer->data, fg->digest, sizeof(fg->digest));
	} else if (xfer->size == sizeof(vdm->data) && len == sizeof(*vdm)) {
		if (xfer->opcode == BATTMGR_XM_PROPERTY_GET)
			memcpy(xfer->data, vdm->data, sizeof(vdm->data));
	} else if (payload == sizeof(msg->intval)) {
		if (msg->intval.result)
			xfer->status = -EREMOTEIO;
		else if (xfer->size != sizeof(msg->intval.value) &&
			 xfer->opcode == BATTMGR_XM_PROPERTY_GET)
			xfer->status = -ENODATA;
		else if (xfer->opcode == BATTMGR_XM_PROPERTY_GET)
			memcpy(xfer->data, &msg->intval.value, sizeof(msg->intval.value));
	} else {
		goto out;
	}
	battmgr->xm_xfer = NULL;
	complete(&xfer->ack);
out:
	spin_unlock_irqrestore(&battmgr->xm_lock, flags);
}

static int qcom_battmgr_xm_read(struct qcom_battmgr *battmgr, u32 prop, u32 *value)
{
	__le32 data = 0;
	int ret;

	ret = qcom_battmgr_xm_request(battmgr, BATTMGR_XM_PROPERTY_GET, prop, &data, sizeof(data));
	if (!ret)
		*value = le32_to_cpu(data);
	return ret;
}

/* Marble's firmware maps VDM commands 1..8 to consecutive properties 0x0a..0x11. */
static u32 qcom_battmgr_vdm_property(u32 command)
{
	return XM_VDM_CHARGER_VERSION + command - 1;
}

/* The Type-C partner and the ADSP may restart independently. */
static bool mipps_same_service(struct qcom_battmgr *bm)
{
	return READ_ONCE(bm->service_up) &&
	       bm->mipps_service == atomic_read(&bm->mipps_epoch);
}

static int mipps_port(struct qcom_battmgr *bm, struct qcom_mipps_port *port)
{
	int ret;

	if (!mipps_same_service(bm))
		return -ENOTCONN;
	ret = qcom_mipps_port_get(bm->dev->parent, port);
	if (ret)
		return ret;
	return port->attachment == bm->mipps_attachment ? 0 : -ESTALE;
}

struct mipps_rpc {
	struct qcom_battmgr *bm;
	u32 opcode;
	u32 prop;
	void *data;
	size_t size;
};

static int mipps_rpc_send(void *arg)
{
	struct mipps_rpc *rpc = arg;
	struct qcom_battmgr *bm = rpc->bm;

	guard(mutex)(&bm->lock);
	if (!mipps_same_service(bm))
		return -ENOTCONN;
	return qcom_battmgr_xm_request(bm, rpc->opcode, rpc->prop, rpc->data, rpc->size);
}

static int mipps_transfer(struct qcom_battmgr *bm, u32 opcode, u32 prop,
			  void *data, size_t size, bool positive)
{
	struct mipps_rpc rpc = { bm, opcode, prop, data, size };
	struct qcom_mipps_port port;
	int ret;

	/* Allow the two cleanup writes while removal drains the worker. */
	if (!READ_ONCE(bm->mipps_enabled) &&
	    (opcode != BATTMGR_XM_PROPERTY_SET ||
	     (prop != XM_VERIFY_PROCESS && prop != XM_PD_VERIFIED) ||
	     size != sizeof(__le32) || *(__le32 *)data))
		return -ESHUTDOWN;

	/* Serialize positive verdicts with observed Type-C connection changes. */
	if (positive)
		return qcom_mipps_port_run(bm->dev->parent, bm->mipps_attachment,
					   mipps_rpc_send, &rpc);
	ret = mipps_port(bm, &port);
	return ret ?: mipps_rpc_send(&rpc);
}

static int mipps_read(struct qcom_battmgr *bm, u32 prop, u32 *v)
{
	__le32 data = 0;
	int ret;

	ret = mipps_transfer(bm, BATTMGR_XM_PROPERTY_GET, prop, &data, sizeof(data), false);
	if (!ret)
		*v = le32_to_cpu(data);
	return ret;
}

static int mipps_write(struct qcom_battmgr *bm, u32 prop, bool value)
{
	__le32 data = cpu_to_le32(value);

	return mipps_transfer(bm, BATTMGR_XM_PROPERTY_SET, prop, &data, sizeof(data),
			      prop == XM_PD_VERIFIED && value);
}

static int mipps_vdm(struct qcom_battmgr *bm, unsigned int cmd, const u8 *bytes, bool verdict)
{
	__le32 words[4] = { cpu_to_le32(verdict) };
	bool result = cmd == 7 || cmd == 6;
	unsigned long deadline;
	unsigned int i, polls;
	u32 state, value;
	int ret;

	if (bytes)
		for (i = 0; i < ARRAY_SIZE(words); i++)
			words[i] = cpu_to_le32(get_unaligned_be32(bytes + 4 * i));

	ret = mipps_transfer(bm, BATTMGR_XM_PROPERTY_SET, qcom_battmgr_vdm_property(cmd),
			     words, bytes ? sizeof(words) : sizeof(words[0]), result && verdict);
	if (ret)
		return ret;

	/* After a data-role swap the adapter may still be discovering its SVID. */
	polls = bytes || cmd == 1 ? 500 : 5;
	deadline = jiffies + 5 * HZ;
	for (i = 0; i < polls; i++) {
		ret = mipps_read(bm, XM_UVDM_STATE, &state);
		if (ret)
			return ret;
		if (state == cmd) {
			if (cmd > 3)
				return 0;
			ret = mipps_read(bm, qcom_battmgr_vdm_property(cmd), &value);
			if (!ret && cmd == 1 && (!value || value == U32_MAX))
				return -ENODATA;
			return ret;
		}
		if (time_after_eq(jiffies, deadline))
			break;
		usleep_range(10000, 11000);
	}
	/* Stock marble continues after a submitted verdict even if state lags. */
	if (!result)
		dev_info(bm->dev, "MiPPS VDM %u timed out in firmware state %u\n",
			 cmd, state);
	return result ? 0 : -ETIMEDOUT;
}

static bool mipps_digest_matches(const struct hmac_sha256_key *key,
				 u8 *message, const u8 *response, u32 id)
{
	u8 digest[SHA256_DIGEST_SIZE];
	bool matched;

	put_unaligned_be32(id, message + MIPPS_CHALLENGE_SIZE);
	hmac_sha256(key, message, MIPPS_CHALLENGE_SIZE + sizeof(id), digest);
	matched = !crypto_memneq(response, digest, MIPPS_CHALLENGE_SIZE);
	memzero_explicit(digest, sizeof(digest));
	return matched;
}

static int mipps_match_adapter(struct qcom_battmgr *bm, const struct mipps_key *key,
			       u8 *message, const u8 *response, u32 *adapter_id)
{
	struct hmac_sha256_key prepared;
	struct qcom_mipps_port port;
	u32 id;
	int ret;

	ret = mipps_read(bm, XM_ADAPTER_ID, &id);
	if (ret)
		return ret;
	hmac_sha256_preparekey(&prepared, key->key, sizeof(key->key));
	if (id && id != U32_MAX && mipps_digest_matches(&prepared, message, response, id))
		goto matched;

	/*
	 * Firmware may omit the public product ID or retain the previous one.
	 * As on piano, match the current challenge against the 16-bit product
	 * space. Only a full response match can identify this attachment.
	 */
	for (id = 0; id <= U16_MAX; id++) {
		if (!(id & 0xff)) {
			if (!READ_ONCE(bm->mipps_enabled)) {
				ret = -ESHUTDOWN;
				goto out;
			}
			ret = mipps_port(bm, &port);
			if (ret)
				goto out;
			cond_resched();
		}
		if (mipps_digest_matches(&prepared, message, response, id))
			goto matched;
	}
	ret = -EKEYREJECTED;
	goto out;
matched:
	*adapter_id = id;
	ret = 0;
out:
	memzero_explicit(&prepared, sizeof(prepared));
	return ret;
}

static int mipps_verify(struct qcom_battmgr *bm, u32 *adapter_id)
{
	const struct mipps_key *key = &mipps_keys[get_random_u32_below(ARRAY_SIZE(mipps_keys))];
	u8 message[MIPPS_CHALLENGE_SIZE + sizeof(u32)], response[MIPPS_CHALLENGE_SIZE];
	__le32 words[4];
	bool matched;
	u32 svid;
	int i, ret;

	get_random_bytes(message, sizeof(response));
	ret = mipps_vdm(bm, 4, key->seed, false);
	if (ret)
		goto out;
	ret = mipps_vdm(bm, 5, message, false);
	if (ret)
		goto out;
	ret = mipps_transfer(bm, BATTMGR_XM_PROPERTY_GET, qcom_battmgr_vdm_property(5),
			     words, sizeof(words), false);
	if (ret)
		goto out;
	for (i = 0; i < ARRAY_SIZE(words); i++)
		put_unaligned_be32(le32_to_cpu(words[i]), response + 4 * i);

	ret = mipps_read(bm, XM_ADAPTER_SVID, &svid);
	if (ret)
		goto out;
	if (svid && svid != XIAOMI_SVID) {
		ret = -ENODEV;
		goto out;
	}
	ret = mipps_match_adapter(bm, key, message, response, adapter_id);
	if (ret && ret != -EKEYREJECTED)
		goto out;
	matched = !ret;
	ret = mipps_vdm(bm, 7, NULL, matched);
	if (!ret)
		ret = mipps_vdm(bm, 6, NULL, matched);
	if (!ret && !matched)
		ret = -EKEYREJECTED;
out:
	memzero_explicit(message, sizeof(message));
	memzero_explicit(response, sizeof(response));
	return ret;
}

static int mipps_usb(struct qcom_battmgr *bm, enum power_supply_property psp, int *value)
{
	union power_supply_propval val;
	int ret;

	ret = power_supply_get_property(bm->usb_psy, psp, &val);
	if (!ret)
		*value = val.intval;
	return ret;
}

static int mipps_candidate(struct qcom_battmgr *bm)
{
	struct qcom_mipps_port port;
	u32 svid, pdo;
	int ret, online;

	ret = mipps_port(bm, &port);
	if (ret)
		return ret;
	if (port.usb_data)
		return -EBUSY;
	ret = mipps_read(bm, XM_ADAPTER_SVID, &svid);
	if (ret)
		return ret;
	if (svid && svid != XIAOMI_SVID)
		return -EOPNOTSUPP;
	ret = mipps_usb(bm, POWER_SUPPLY_PROP_ONLINE, &online);
	if (ret || !online)
		return ret ?: -EAGAIN;
	/* A second source PDO qualifies a charge-only PD port for discovery. */
	ret = mipps_read(bm, XM_PDO2, &pdo);
	if (ret)
		return ret;
	return pdo && pdo != U32_MAX ? 0 : -EAGAIN;
}

static int mipps_authenticate(struct qcom_battmgr *bm, u32 *adapter_id)
{
	struct qcom_mipps_port port;
	bool swapped = false, discovered = false;
	unsigned long deadline;
	int cmd, ret, clear, online;
	u32 verified;

	ret = mipps_write(bm, XM_VERIFY_PROCESS, true);
	if (ret)
		goto finish;
	ret = mipps_candidate(bm);
	if (ret)
		goto finish;
	ret = mipps_port(bm, &port);
	if (ret)
		goto finish;
	if (!port.host && bm->mipps_tried_swap) {
		ret = -EALREADY;
		goto finish;
	}
	ret = qcom_mipps_port_host(bm->dev->parent, bm->mipps_attachment, &swapped);
	bm->mipps_tried_swap |= swapped;
	if (ret) {
		dev_info(bm->dev, "MiPPS could not enter USB host data role (%d)\n", ret);
		goto finish;
	}
	for (cmd = 1; cmd <= 3; cmd++) {
		ret = mipps_vdm(bm, cmd, NULL, false);
		/* Version is an idempotent query. The first request can precede
		 * the charger's entry into vendor messaging after the role swap.
		 */
		if (cmd == 1 && ret == -ETIMEDOUT && swapped)
			ret = mipps_vdm(bm, cmd, NULL, false);
		if (ret)
			goto finish;
		discovered = true;
	}
	ret = mipps_verify(bm, adapter_id);
	if (ret)
		goto finish;
	deadline = jiffies + 5 * HZ;
	do {
		ret = mipps_port(bm, &port);
		if (ret)
			goto finish;
		ret = mipps_usb(bm, POWER_SUPPLY_PROP_ONLINE, &online);
		if (ret || online)
			break;
		msleep(100);
	} while (time_before(jiffies, deadline));
	if (!ret && !online)
		ret = -ETIMEDOUT;
finish:
	/* Stock marble ends verification mode before reporting the verdict. */
	clear = mipps_write(bm, XM_VERIFY_PROCESS, false);
	ret = ret ?: clear;
	if (!ret)
		ret = mipps_write(bm, XM_PD_VERIFIED, true);
	if (!ret) {
		ret = mipps_read(bm, XM_PD_VERIFIED, &verified);
		if (!ret && verified != 1)
			ret = -EIO;
	}
	if (!ret) {
		bm->mipps_kept_host = swapped;
	} else {
		if (discovered)
			mipps_write(bm, XM_PD_VERIFIED, false);
		if (swapped) {
			clear = qcom_mipps_port_restore(bm->dev->parent, bm->mipps_attachment);
			if (clear && clear != -ENOTCONN && clear != -ESTALE)
				dev_warn(bm->dev, "MiPPS could not restore USB device role (%d)\n",
					 clear);
		}
	}
	return ret;
}

static void mipps_queue(struct qcom_battmgr *bm, unsigned long delay)
{
	unsigned long flags;

	spin_lock_irqsave(&bm->xm_lock, flags);
	if (bm->mipps_enabled)
		queue_delayed_work(system_freezable_wq, &bm->mipps_work, delay);
	spin_unlock_irqrestore(&bm->xm_lock, flags);
}

static void qcom_battmgr_mipps_work(struct work_struct *work)
{
	struct qcom_battmgr *bm = container_of(to_delayed_work(work), struct qcom_battmgr,
					       mipps_work);
	struct qcom_mipps_port port;
	u32 adapter_id;
	int ret, epoch = atomic_read(&bm->mipps_epoch);

	if (!READ_ONCE(bm->service_up) || qcom_mipps_port_get(bm->dev->parent, &port))
		return;
	if (port.attachment != bm->mipps_attachment || epoch != bm->mipps_service) {
		bm->mipps_attachment = port.attachment;
		bm->mipps_service = epoch;
		bm->mipps_attempts = 0;
		bm->mipps_tried_swap = false;
		bm->mipps_kept_host = false;
		bm->mipps_settle_until = jiffies + 12 * HZ;
	}
	if (bm->mipps_attempts >= 2)
		return;
	ret = mipps_candidate(bm);
	if (ret) {
		if (ret == -EAGAIN && time_before(jiffies, bm->mipps_settle_until))
			mipps_queue(bm, msecs_to_jiffies(500));
		return;
	}
	bm->mipps_attempts++;
	ret = mipps_authenticate(bm, &adapter_id);
	if (!ret) {
		bm->mipps_attempts = 2;
		dev_info(bm->dev, "MiPPS adapter %08x authenticated\n", adapter_id);
		power_supply_changed(bm->usb_psy);
	} else {
		dev_info(bm->dev, "MiPPS adapter authentication failed (%d)\n", ret);
		if (ret == -EKEYREJECTED || ret == -EBUSY || bm->mipps_tried_swap)
			bm->mipps_attempts = 2;
		else if (bm->mipps_attempts < 2)
			mipps_queue(bm, HZ);
	}
}

static int qcom_battmgr_mipps_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct qcom_battmgr *bm = container_of(nb, struct qcom_battmgr, mipps_nb);

	if (data == bm->dev->parent)
		mipps_queue(bm, msecs_to_jiffies(250));
	return NOTIFY_OK;
}

static void qcom_battmgr_mipps_stop(void *data)
{
	struct qcom_battmgr *bm = data;
	unsigned long flags;

	spin_lock_irqsave(&bm->xm_lock, flags);
	WRITE_ONCE(bm->mipps_enabled, false);
	spin_unlock_irqrestore(&bm->xm_lock, flags);
	qcom_mipps_unregister_notifier(&bm->mipps_nb);
	cancel_delayed_work_sync(&bm->mipps_work);
	if (bm->mipps_kept_host && mipps_same_service(bm))
		qcom_mipps_port_restore(bm->dev->parent, bm->mipps_attachment);
}

static int qcom_battmgr_pm_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct qcom_battmgr *bm = container_of(nb, struct qcom_battmgr, pm_nb);
	int ret;

	switch (action) {
	case PM_SUSPEND_PREPARE:
		if (bm->mipps_attachment && mipps_same_service(bm)) {
			ret = qcom_mipps_port_restore(bm->dev->parent, bm->mipps_attachment);
			if (ret && ret != -ENOTCONN && ret != -ESTALE)
				dev_warn(bm->dev,
					 "failed to restore USB device role before suspend: %d\n",
					 ret);
			else
				WRITE_ONCE(bm->mipps_kept_host, false);
		}
		break;
	case PM_POST_SUSPEND:
		mipps_queue(bm, msecs_to_jiffies(250));
		break;
	}

	return NOTIFY_OK;
}

static void qcom_battmgr_pm_stop(void *data)
{
	struct qcom_battmgr *bm = data;

	unregister_pm_notifier(&bm->pm_nb);
}

static ssize_t request_vdm_cmd_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct qcom_battmgr *battmgr = dev_get_drvdata(dev);
	__le32 response[4] = {};
	u32 state, value;
	int ret;

	guard(mutex)(&battmgr->lock);
	ret = qcom_battmgr_xm_read(battmgr, XM_UVDM_STATE, &state);
	if (ret)
		return ret;

	switch (state) {
	case 1: /* charger version */
	case 2: /* charger voltage */
	case 3: /* charger temperature */
		ret = qcom_battmgr_xm_read(battmgr, qcom_battmgr_vdm_property(state), &value);
		if (ret)
			return ret;
		return sysfs_emit(buf, "%u,%u\n", state, value);
	case 5: /* adapter's response to the challenge */
		ret = qcom_battmgr_xm_request(battmgr, BATTMGR_XM_PROPERTY_GET,
					      qcom_battmgr_vdm_property(state),
					      response, sizeof(response));
		if (ret)
			return ret;
		return sysfs_emit(buf, "%u,%08x%08x%08x%08x\n", state,
				  le32_to_cpu(response[0]), le32_to_cpu(response[1]),
				  le32_to_cpu(response[2]), le32_to_cpu(response[3]));
	default:
		return sysfs_emit(buf, "%u,Null\n", state);
	}
}

static DEVICE_ATTR_RO(request_vdm_cmd);

struct qcom_battmgr_xm_attr {
	struct device_attribute attr;
	u32 property;
	bool hex;
};

static ssize_t qcom_battmgr_xm_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct qcom_battmgr_xm_attr *xm = container_of(attr, struct qcom_battmgr_xm_attr, attr);
	struct qcom_battmgr *battmgr = dev_get_drvdata(dev);
	u32 value;
	int ret;

	guard(mutex)(&battmgr->lock);
	ret = qcom_battmgr_xm_read(battmgr, xm->property, &value);
	if (ret)
		return ret;
	return sysfs_emit(buf, xm->hex ? "%08x\n" : "%u\n", value);
}

#define XM_RO(_name, _property, _hex)				\
	static struct qcom_battmgr_xm_attr xm_##_name = {			\
		.attr = __ATTR(_name, 0444, qcom_battmgr_xm_show, NULL),	\
		.property = _property, .hex = _hex,			\
	}

XM_RO(verify_process, XM_VERIFY_PROCESS, false);
/* Preserve the spelling of the original sysfs ABI. */
XM_RO(pd_verifed, XM_PD_VERIFIED, false);
XM_RO(adapter_id, XM_ADAPTER_ID, true);
XM_RO(adapter_svid, XM_ADAPTER_SVID, false);
XM_RO(pdo2, XM_PDO2, true);
XM_RO(pump_main_ibus_ma, XM_PUMP_MAIN_IBUS, false);
XM_RO(pump_slave_ibus_ma, XM_PUMP_SLAVE_IBUS, false);
XM_RO(pump_vbus_mv, XM_PUMP_VBUS, false);

/* Both profiles are explicitly supported by the published sheng verifier. */
static bool marble_fg_matches(const u8 *challenge, const u8 *response)
{
	u8 expected[SHA256_DIGEST_SIZE];
	bool matched = false;
	int i;

	for (i = 0; i < ARRAY_SIZE(marble_fg_profiles); i++) {
		hmac_sha256_usingrawkey(marble_fg_profiles[i], sizeof(marble_fg_profiles[i]),
					challenge, SHA256_DIGEST_SIZE, expected);
		matched |= !crypto_memneq(response, expected, sizeof(expected));
	}
	memzero_explicit(expected, sizeof(expected));
	return matched;
}

/* Presence and USB edges invalidate a challenge, including during the firmware wait. */
static int marble_fg_check_connection(struct marble_fg_guard *guard)
{
	struct qcom_battmgr *bm = guard->bm;
	int ret;

	lockdep_assert_held(&bm->lock);
	if (!marble_fg_valid(guard))
		return -ESTALE;
	ret = qcom_battmgr_request_property(bm, BATTMGR_BAT_PROPERTY_GET, BATT_PRESENT, 0);
	if (ret)
		return ret < 0 ? ret : -EREMOTEIO;
	if (!bm->info.present)
		return -ENODEV;
	ret = qcom_battmgr_request_property(bm, BATTMGR_USB_PROPERTY_GET, USB_ONLINE, 0);
	if (ret)
		return ret < 0 ? ret : -EREMOTEIO;
	return marble_fg_valid(guard) ? 0 : -ESTALE;
}

/* 0 denotes a fresh proof and readback, 1 an already authenticated gauge. */
static int marble_fg_authenticate(struct qcom_battmgr *bm, int generation)
{
	struct marble_fg_guard guard = {
		.bm = bm,
		.generation = generation,
		.deadline = ktime_add_ms(ktime_get_boottime(), 12000),
	};
	u8 challenge[SHA256_DIGEST_SIZE], response[SHA256_DIGEST_SIZE];
	__le32 status = 0;
	int i, ret;

	mutex_lock(&bm->lock);
	ret = marble_fg_check_connection(&guard);
	if (ret)
		goto unlock;
	ret = qcom_battmgr_xm_session_request(bm, BATTMGR_XM_PROPERTY_GET, XM_FG_AUTHENTIC,
					      &status, sizeof(status), &guard);
	if (ret)
		goto unlock;
	if (le32_to_cpu(status) > 1) {
		ret = -EBADMSG;
		goto unlock;
	}
	dev_info(bm->dev, "main fuel gauge: initial ADSP authentic=%u\n", le32_to_cpu(status));
	if (status) {
		ret = 1;
		goto unlock;
	}

	get_random_bytes(challenge, sizeof(challenge));
	ret = qcom_battmgr_xm_session_request(bm, BATTMGR_XM_PROPERTY_SET, XM_VERIFY_DIGEST,
					      challenge, sizeof(challenge), &guard);
	if (ret)
		goto unlock;

	/* Stock waits 1.4 s. Some firmware returns the SET echo until the gauge is ready. */
	for (i = 0; i < 5; i++) {
		mutex_unlock(&bm->lock);
		msleep(i ? 500 : 1400);
		mutex_lock(&bm->lock);
		ret = qcom_battmgr_xm_session_request(bm, BATTMGR_XM_PROPERTY_GET, XM_VERIFY_DIGEST,
						      response, sizeof(response), &guard);
		if (ret)
			goto unlock;
		if (crypto_memneq(response, challenge, sizeof(response)))
			break;
	}
	if (i == 5) {
		ret = -EBADMSG;
		goto unlock;
	}
	if (!marble_fg_matches(challenge, response)) {
		ret = -EKEYREJECTED;
		goto unlock;
	}

	ret = marble_fg_check_connection(&guard);
	if (ret)
		goto unlock;
	status = cpu_to_le32(1);
	ret = qcom_battmgr_xm_session_request(bm, BATTMGR_XM_PROPERTY_SET, XM_FG_AUTHENTIC,
					      &status, sizeof(status), &guard);
	if (ret)
		goto unlock;
	status = 0;
	ret = qcom_battmgr_xm_session_request(bm, BATTMGR_XM_PROPERTY_GET, XM_FG_AUTHENTIC,
					      &status, sizeof(status), &guard);
	if (!ret && le32_to_cpu(status) != 1)
		ret = -EIO;
	if (!ret)
		dev_info(bm->dev, "main fuel gauge: fresh HMAC matched, ADSP authentic=1\n");
unlock:
	mutex_unlock(&bm->lock);
	memzero_explicit(challenge, sizeof(challenge));
	memzero_explicit(response, sizeof(response));
	return ret;
}

static void marble_fg_queue(struct qcom_battmgr *bm, unsigned long delay)
{
	unsigned long flags;

	spin_lock_irqsave(&bm->xm_lock, flags);
	if (bm->fg_enabled && READ_ONCE(bm->service_up))
		queue_delayed_work(system_freezable_wq, &bm->fg_work, delay);
	spin_unlock_irqrestore(&bm->xm_lock, flags);
}

#define MARBLE_FG_MAX_ATTEMPTS	3

static void qcom_battmgr_fg_work(struct work_struct *work)
{
	struct qcom_battmgr *bm = container_of(to_delayed_work(work), struct qcom_battmgr,
					       fg_work);
	int generation = atomic_read(&bm->fg_generation);
	int ret;

	if (!READ_ONCE(bm->fg_enabled) || !READ_ONCE(bm->service_up))
		return;
	if (generation != bm->fg_work_generation) {
		bm->fg_work_generation = generation;
		bm->fg_attempts = 0;
	}
	if (bm->fg_attempts >= MARBLE_FG_MAX_ATTEMPTS) {
		struct marble_fg_guard guard = {
			.bm = bm, .generation = generation,
			.deadline = ktime_add_ms(ktime_get_boottime(), 12000),
		};

		/* A USB notification can report a new cable even without any sysfs readers. */
		mutex_lock(&bm->lock);
		marble_fg_check_connection(&guard);
		mutex_unlock(&bm->lock);
		return;
	}
	if (!rng_is_initialized()) {
		marble_fg_queue(bm, HZ);
		return;
	}
	bm->fg_attempts++;
	ret = marble_fg_authenticate(bm, generation);
	if (generation != atomic_read(&bm->fg_generation)) {
		marble_fg_queue(bm, HZ);
		return;
	}
	if (ret >= 0) {
		bm->fg_attempts = MARBLE_FG_MAX_ATTEMPTS;
		if (!ret)
			power_supply_changed(bm->bat_psy);
		return;
	}
	dev_info(bm->dev, "main fuel gauge: authentication attempt %u/%u failed (%d)\n",
		 bm->fg_attempts, MARBLE_FG_MAX_ATTEMPTS, ret);
	if (bm->fg_attempts < MARBLE_FG_MAX_ATTEMPTS)
		marble_fg_queue(bm, 2 * HZ);
}

static void marble_fg_stop(void *data)
{
	struct qcom_battmgr *bm = data;

	mutex_lock(&bm->lock);
	spin_lock_irq(&bm->xm_lock);
	WRITE_ONCE(bm->fg_enabled, false);
	spin_unlock_irq(&bm->xm_lock);
	mutex_unlock(&bm->lock);
	cancel_delayed_work_sync(&bm->fg_work);
}

static ssize_t authentic_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct qcom_battmgr *battmgr = dev_get_drvdata(dev);
	u32 value;
	int ret;

	guard(mutex)(&battmgr->lock);
	ret = qcom_battmgr_xm_read(battmgr, XM_FG_AUTHENTIC, &value);
	if (ret)
		return ret;
	if (value > 1)
		return -EBADMSG;
	return sysfs_emit(buf, "%u\n", value);
}

static DEVICE_ATTR_RO(authentic);

static struct attribute *qcom_battmgr_xm_attrs[] = {
	&dev_attr_authentic.attr,
	&dev_attr_request_vdm_cmd.attr,
	&xm_verify_process.attr.attr,
	&xm_pd_verifed.attr.attr,
	&xm_adapter_id.attr.attr,
	&xm_adapter_svid.attr.attr,
	&xm_pdo2.attr.attr,
	&xm_pump_main_ibus_ma.attr.attr,
	&xm_pump_slave_ibus_ma.attr.attr,
	&xm_pump_vbus_mv.attr.attr,
	NULL,
};

static const struct attribute_group qcom_battmgr_xm_group = {
	.name = "xiaomi",
	.attrs = qcom_battmgr_xm_attrs,
};

static void qcom_battmgr_callback(const void *data, size_t len, void *priv)
{
	const struct pmic_glink_hdr *hdr = data;
	struct qcom_battmgr *battmgr = priv;
	unsigned int opcode = le32_to_cpu(hdr->opcode);

	if (opcode == BATTMGR_XM_PROPERTY_GET || opcode == BATTMGR_XM_PROPERTY_SET)
		qcom_battmgr_xm_response(battmgr, data, len);
	else if (opcode == BATTMGR_NOTIFICATION)
		qcom_battmgr_notification(battmgr, data, len);
	else if (battmgr->variant == QCOM_BATTMGR_SC8280XP ||
		 battmgr->variant == QCOM_BATTMGR_X1E80100)
		qcom_battmgr_sc8280xp_callback(battmgr, data, len);
	else
		qcom_battmgr_sm8350_callback(battmgr, data, len);
}

static void qcom_battmgr_enable_worker(struct work_struct *work)
{
	struct qcom_battmgr *battmgr = container_of(work, struct qcom_battmgr, enable_work);
	struct qcom_battmgr_enable_request req = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_NOTIFY),
		.hdr.opcode = cpu_to_le32(BATTMGR_REQUEST_NOTIFICATION),
	};
	int ret;

	mutex_lock(&battmgr->lock);
	ret = qcom_battmgr_request(battmgr, &req, sizeof(req));
	mutex_unlock(&battmgr->lock);
	if (ret)
		dev_err(battmgr->dev, "failed to request power notifications\n");

	marble_fg_queue(battmgr, msecs_to_jiffies(500));
	mipps_queue(battmgr, msecs_to_jiffies(250));

	/* Properties returned -EAGAIN until now, make userspace re-read them */
	power_supply_changed(battmgr->bat_psy);
	power_supply_changed(battmgr->usb_psy);
}

static void qcom_battmgr_pdr_notify(void *priv, int state)
{
	struct qcom_battmgr *battmgr = priv;
	unsigned long flags;

	spin_lock_irqsave(&battmgr->xm_lock, flags);
	if (state == SERVREG_SERVICE_STATE_UP) {
		if (!battmgr->stopping) {
			WRITE_ONCE(battmgr->service_up, true);
			schedule_work(&battmgr->enable_work);
		}
	} else {
		WRITE_ONCE(battmgr->service_up, false);
		atomic_inc(&battmgr->mipps_epoch);
		atomic_inc(&battmgr->fg_generation);
		if (battmgr->xm_xfer) {
			battmgr->xm_xfer->status = -ENOTCONN;
			complete(&battmgr->xm_xfer->ack);
			battmgr->xm_xfer = NULL;
		}
	}
	spin_unlock_irqrestore(&battmgr->xm_lock, flags);
}

static void qcom_battmgr_stop_notifications(void *data)
{
	struct qcom_battmgr *bm = data;

	spin_lock_irq(&bm->xm_lock);
	bm->stopping = true;
	spin_unlock_irq(&bm->xm_lock);
	cancel_work_sync(&bm->enable_work);
}

static const struct of_device_id qcom_battmgr_of_variants[] = {
	{ .compatible = "qcom,glymur-pmic-glink", .data = (void *)QCOM_BATTMGR_X1E80100 },
	{ .compatible = "qcom,kaanapali-pmic-glink", .data = (void *)QCOM_BATTMGR_SM8550 },
	{ .compatible = "qcom,sc8180x-pmic-glink", .data = (void *)QCOM_BATTMGR_SC8280XP },
	{ .compatible = "qcom,sc8280xp-pmic-glink", .data = (void *)QCOM_BATTMGR_SC8280XP },
	{ .compatible = "qcom,sm8550-pmic-glink", .data = (void *)QCOM_BATTMGR_SM8550 },
	{ .compatible = "qcom,x1e80100-pmic-glink", .data = (void *)QCOM_BATTMGR_X1E80100 },
	/* Unmatched devices falls back to QCOM_BATTMGR_SM8350 */
	{}
};

static char *qcom_battmgr_battery[] = { "battery" };

static int qcom_battmgr_probe(struct auxiliary_device *adev,
			      const struct auxiliary_device_id *id)
{
	const struct power_supply_desc *psy_desc;
	struct power_supply_config psy_cfg_supply = {};
	struct power_supply_config psy_cfg = {};
	const struct of_device_id *match;
	struct qcom_battmgr *battmgr;
	struct device *dev = &adev->dev;
	int ret;

	battmgr = devm_kzalloc(dev, sizeof(*battmgr), GFP_KERNEL);
	if (!battmgr)
		return -ENOMEM;

	battmgr->dev = dev;

	psy_cfg.drv_data = battmgr;
	psy_cfg.fwnode = dev_fwnode(&adev->dev);

	/* Property-based firmware reports charge; info-based firmware overrides it. */
	battmgr->unit = QCOM_BATTMGR_UNIT_mAh;

	psy_cfg_supply.drv_data = battmgr;
	psy_cfg_supply.fwnode = dev_fwnode(&adev->dev);
	psy_cfg_supply.supplied_to = qcom_battmgr_battery;
	psy_cfg_supply.num_supplicants = 1;

	mutex_init(&battmgr->lock);
	spin_lock_init(&battmgr->xm_lock);
	init_completion(&battmgr->ack);

	match = of_match_device(qcom_battmgr_of_variants, dev->parent);
	if (match)
		battmgr->variant = (unsigned long)match->data;
	else
		battmgr->variant = QCOM_BATTMGR_SM8350;

	if (battmgr->variant == QCOM_BATTMGR_SM8350 ||
	    battmgr->variant == QCOM_BATTMGR_SM8550)
		battmgr->unit = QCOM_BATTMGR_UNIT_mAh;

	battmgr->bat_const_curr_id = of_device_is_compatible(dev->parent->of_node,
							      "qcom,sm8475-pmic-glink");

	ret = qcom_battmgr_charge_control_thresholds_init(battmgr);
	if (ret < 0)
		return dev_err_probe(dev, ret,
				     "failed to init battery charge control thresholds\n");

	if (battmgr->variant == QCOM_BATTMGR_SC8280XP ||
	    battmgr->variant == QCOM_BATTMGR_X1E80100) {
		if (battmgr->variant == QCOM_BATTMGR_X1E80100)
			psy_desc = &x1e80100_bat_psy_desc;
		else
			psy_desc = &sc8280xp_bat_psy_desc;

		battmgr->bat_psy = devm_power_supply_register(dev, psy_desc, &psy_cfg);
		if (IS_ERR(battmgr->bat_psy))
			return dev_err_probe(dev, PTR_ERR(battmgr->bat_psy),
					     "failed to register battery power supply\n");

		battmgr->ac_psy = devm_power_supply_register(dev, &sc8280xp_ac_psy_desc, &psy_cfg_supply);
		if (IS_ERR(battmgr->ac_psy))
			return dev_err_probe(dev, PTR_ERR(battmgr->ac_psy),
					     "failed to register AC power supply\n");

		battmgr->usb_psy = devm_power_supply_register(dev, &sc8280xp_usb_psy_desc, &psy_cfg_supply);
		if (IS_ERR(battmgr->usb_psy))
			return dev_err_probe(dev, PTR_ERR(battmgr->usb_psy),
					     "failed to register USB power supply\n");

		battmgr->wls_psy = devm_power_supply_register(dev, &sc8280xp_wls_psy_desc, &psy_cfg_supply);
		if (IS_ERR(battmgr->wls_psy))
			return dev_err_probe(dev, PTR_ERR(battmgr->wls_psy),
					     "failed to register wireless charing power supply\n");
	} else {
		if (battmgr->variant == QCOM_BATTMGR_SM8550)
			psy_desc = &sm8550_bat_psy_desc;
		else
			psy_desc = &sm8350_bat_psy_desc;

		battmgr->bat_psy = devm_power_supply_register(dev, psy_desc, &psy_cfg);
		if (IS_ERR(battmgr->bat_psy))
			return dev_err_probe(dev, PTR_ERR(battmgr->bat_psy),
					     "failed to register battery power supply\n");

		/* Optional monitored-battery node, for the design voltage */
		if (power_supply_get_battery_info(battmgr->bat_psy, &battmgr->bat_info))
			battmgr->bat_info = NULL;

		battmgr->usb_psy = devm_power_supply_register(dev, &sm8350_usb_psy_desc, &psy_cfg_supply);
		if (IS_ERR(battmgr->usb_psy))
			return dev_err_probe(dev, PTR_ERR(battmgr->usb_psy),
					     "failed to register USB power supply\n");

		battmgr->wls_psy = devm_power_supply_register(dev, &sm8350_wls_psy_desc, &psy_cfg_supply);
		if (IS_ERR(battmgr->wls_psy))
			return dev_err_probe(dev, PTR_ERR(battmgr->wls_psy),
					     "failed to register wireless charing power supply\n");
	}

	INIT_WORK(&battmgr->enable_work, qcom_battmgr_enable_worker);
	battmgr->client = devm_pmic_glink_client_alloc(dev, PMIC_GLINK_OWNER_BATTMGR,
						       qcom_battmgr_callback,
						       qcom_battmgr_pdr_notify,
						       battmgr);
	if (IS_ERR(battmgr->client))
		return PTR_ERR(battmgr->client);

	/* Drain the notifier work while its GLINK client is still valid. */
	ret = devm_add_action_or_reset(dev, qcom_battmgr_stop_notifications, battmgr);
	if (ret)
		return ret;
	pmic_glink_client_register(battmgr->client);

	if (battmgr->bat_const_curr_id && of_machine_is_compatible("xiaomi,marble")) {
		dev_set_drvdata(dev, battmgr);
		ret = devm_device_add_group(dev, &qcom_battmgr_xm_group);
		if (ret)
			return ret;

		INIT_DELAYED_WORK(&battmgr->fg_work, qcom_battmgr_fg_work);
		spin_lock_irq(&battmgr->xm_lock);
		WRITE_ONCE(battmgr->fg_enabled, true);
		spin_unlock_irq(&battmgr->xm_lock);
		ret = devm_add_action_or_reset(dev, marble_fg_stop, battmgr);
		if (ret)
			return ret;
		marble_fg_queue(battmgr, msecs_to_jiffies(500));

		if (!IS_REACHABLE(CONFIG_TYPEC_UCSI))
			return 0;
		INIT_DELAYED_WORK(&battmgr->mipps_work, qcom_battmgr_mipps_work);
		battmgr->mipps_nb.notifier_call = qcom_battmgr_mipps_notify;
		ret = qcom_mipps_register_notifier(&battmgr->mipps_nb);
		if (ret)
			return ret;
		spin_lock_irq(&battmgr->xm_lock);
		WRITE_ONCE(battmgr->mipps_enabled, true);
		spin_unlock_irq(&battmgr->xm_lock);
		ret = devm_add_action_or_reset(dev, qcom_battmgr_mipps_stop, battmgr);
		if (ret)
			return ret;
		battmgr->pm_nb.notifier_call = qcom_battmgr_pm_notify;
		ret = register_pm_notifier(&battmgr->pm_nb);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(dev, qcom_battmgr_pm_stop, battmgr);
		if (ret)
			return ret;
		mipps_queue(battmgr, msecs_to_jiffies(250));
	}

	return 0;
}

static const struct auxiliary_device_id qcom_battmgr_id_table[] = {
	{ .name = "pmic_glink.power-supply", },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, qcom_battmgr_id_table);

static struct auxiliary_driver qcom_battmgr_driver = {
	.name = "pmic_glink_power_supply",
	.probe = qcom_battmgr_probe,
	.id_table = qcom_battmgr_id_table,
};

module_auxiliary_driver(qcom_battmgr_driver);

MODULE_DESCRIPTION("Qualcomm PMIC GLINK battery manager driver");
MODULE_LICENSE("GPL");
