/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_USB_QCOM_MIPPS_H
#define _LINUX_USB_QCOM_MIPPS_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct device;
struct notifier_block;

struct qcom_mipps_port {
	u64 attachment;
	bool host;
	bool usb_data;
};

/* glink is the common PMIC GLINK parent of the UCSI and battmgr devices. */
#if IS_REACHABLE(CONFIG_TYPEC_UCSI)
int qcom_mipps_port_get(struct device *glink, struct qcom_mipps_port *state);
int qcom_mipps_port_host(struct device *glink, u64 attachment, bool *swapped);
int qcom_mipps_port_restore(struct device *glink, u64 attachment);
/* fn may sleep for one bounded RPC; it must not re-enter UCSI. */
int qcom_mipps_port_run(struct device *glink, u64 attachment,
			int (*fn)(void *), void *data);
/* Callbacks receive the GLINK parent as data; they may only queue work. */
int qcom_mipps_register_notifier(struct notifier_block *nb);
int qcom_mipps_unregister_notifier(struct notifier_block *nb);
#else
static inline int qcom_mipps_port_get(struct device *glink,
				      struct qcom_mipps_port *state)
{
	return -EOPNOTSUPP;
}
static inline int qcom_mipps_port_host(struct device *glink, u64 attachment,
				       bool *swapped)
{
	*swapped = false;
	return -EOPNOTSUPP;
}
static inline int qcom_mipps_port_restore(struct device *glink, u64 attachment)
{
	return -EOPNOTSUPP;
}
static inline int qcom_mipps_port_run(struct device *glink, u64 attachment,
				      int (*fn)(void *), void *data)
{
	return -EOPNOTSUPP;
}
static inline int qcom_mipps_register_notifier(struct notifier_block *nb)
{
	return -EOPNOTSUPP;
}
static inline int qcom_mipps_unregister_notifier(struct notifier_block *nb)
{
	return 0;
}
#endif
#endif
