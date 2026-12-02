// SPDX-License-Identifier: GPL-2.0-only
/* Coordinate marble's charger VDMs with its physical PD connection. */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/suspend.h>
#include <linux/usb/gadget.h>
#include <linux/usb/qcom_mipps.h>

#include "ucsi.h"

/* Marble has one connector. Keep connector storage live across sleeping calls. */
static DECLARE_RWSEM(port_lifetime);
static DEFINE_MUTEX(role_lock);
static BLOCKING_NOTIFIER_HEAD(port_notifier);
static struct ucsi_connector *marble_port;
static atomic64_t generation = ATOMIC64_INIT(0);
static bool available;

static bool managed(struct ucsi_connector *con)
{
	return con->num == 1 && of_machine_is_compatible("xiaomi,marble") &&
		of_device_is_compatible(con->ucsi->dev->of_node,
					"qcom,sm8475-pmic-glink");
}

static void notify(struct ucsi_connector *con)
{
	blocking_notifier_call_chain(&port_notifier, 0, con->ucsi->dev->parent);
}

void ucsi_mipps_port_add(struct ucsi_connector *con)
{
	if (!managed(con))
		return;

	down_write(&port_lifetime);
	WRITE_ONCE(marble_port, con);
	atomic64_inc(&generation);
	WRITE_ONCE(available, true);
	up_write(&port_lifetime);
	notify(con);
}

void ucsi_mipps_port_del(struct ucsi_connector *con)
{
	if (READ_ONCE(marble_port) != con)
		return;

	mutex_lock(&con->lock);
	WRITE_ONCE(available, false);
	atomic64_inc(&generation);
	mutex_unlock(&con->lock);

	down_write(&port_lifetime);
	WRITE_ONCE(marble_port, NULL);
	up_write(&port_lifetime);
	notify(con);
}

void ucsi_mipps_port_changed(struct ucsi_connector *con, bool new_connection)
{
	lockdep_assert_held(&con->lock);
	if (READ_ONCE(marble_port) != con)
		return;

	if (new_connection)
		atomic64_inc(&generation);
	notify(con);
}

/* Serialize charger requests with data/power role requests from sysfs. */
void ucsi_mipps_role_lock(struct ucsi_connector *con)
{
	if (managed(con))
		mutex_lock(&role_lock);
}

void ucsi_mipps_role_unlock(struct ucsi_connector *con)
{
	if (managed(con))
		mutex_unlock(&role_lock);
}

int qcom_mipps_register_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&port_notifier, nb);
}
EXPORT_SYMBOL_GPL(qcom_mipps_register_notifier);

int qcom_mipps_unregister_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&port_notifier, nb);
}
EXPORT_SYMBOL_GPL(qcom_mipps_unregister_notifier);

static struct ucsi_connector *port_for(struct device *glink)
{
	if (!marble_port || marble_port->ucsi->dev->parent != glink)
		return NULL;
	return marble_port;
}

static int snapshot(struct ucsi_connector *con, u64 attachment,
		    struct qcom_mipps_port *state)
{
	int type;

	lockdep_assert_held(&con->lock);
	state->attachment = atomic64_read(&generation);
	if (!READ_ONCE(available) || !con->partner ||
	    !UCSI_CONSTAT(con, CONNECTED) ||
	    UCSI_CONSTAT(con, PWR_DIR) != TYPEC_SINK ||
	    (attachment && attachment != state->attachment))
		return -ENOTCONN;
	if (UCSI_CONSTAT(con, PWR_OPMODE) != UCSI_CONSTAT_PWR_OPMODE_PD)
		return -EAGAIN;
	if (UCSI_CONSTAT(con, PARTNER_FLAG_ALT_MODE) ||
	    UCSI_CONSTAT(con, PARTNER_FLAG_USB4_GEN3) ||
	    UCSI_CONSTAT(con, PARTNER_FLAG_USB4_GEN4))
		return -EBUSY;
	type = UCSI_CONSTAT(con, PARTNER_TYPE);
	if (type != UCSI_CONSTAT_PARTNER_TYPE_UFP &&
	    type != UCSI_CONSTAT_PARTNER_TYPE_CABLE_AND_UFP &&
	    type != UCSI_CONSTAT_PARTNER_TYPE_DFP)
		return -EOPNOTSUPP;
	state->host = type != UCSI_CONSTAT_PARTNER_TYPE_DFP;
	state->usb_data = UCSI_CONSTAT(con, PARTNER_FLAG_USB);
	return 0;
}

int qcom_mipps_port_get(struct device *glink, struct qcom_mipps_port *state)
{
	struct ucsi_connector *con;
	int ret = -ENOTCONN;

	down_read(&port_lifetime);
	con = port_for(glink);
	if (con) {
		mutex_lock(&con->lock);
		ret = snapshot(con, 0, state);
		mutex_unlock(&con->lock);
	}
	up_read(&port_lifetime);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_mipps_port_get);

static int match_gadget(struct device *dev, const void *unused)
{
	return dev->bus && !strcmp(dev->bus->name, "gadget");
}

static int check_udc_idle(struct ucsi_connector *con)
{
	struct fwnode_handle *ep, *node;
	struct device *controller, *dev;
	struct usb_gadget *gadget;
	unsigned long flags;
	bool idle;

	ep = fwnode_graph_get_endpoint_by_id(con->typec_cap.fwnode, 0, 0, 0);
	if (!ep)
		return -ENODEV;
	node = fwnode_graph_get_remote_port_parent(ep);
	fwnode_handle_put(ep);
	if (!node)
		return -ENODEV;
	controller = bus_find_device_by_fwnode(&platform_bus_type, node);
	fwnode_handle_put(node);
	if (!controller)
		return -ENODEV;
	dev = device_find_child(controller, NULL, match_gadget);
	put_device(controller);
	if (!dev)
		return -ENODEV;

	gadget = dev_to_usb_gadget(dev);
	spin_lock_irqsave(&gadget->state_lock, flags);
	idle = !gadget->teardown && gadget->state == USB_STATE_NOTATTACHED;
	spin_unlock_irqrestore(&gadget->state_lock, flags);
	put_device(dev);
	return idle ? 0 : -EBUSY;
}

/* A queued connector change can belong to a replacement partner. */
static void drain_port_event(struct ucsi_connector *con)
{
	if (test_bit(EVENT_PENDING, &con->ucsi->flags))
		flush_work(&con->work);
}

/* Wait for both the negotiated PD role and the asynchronous DWC3 role. */
static int set_role(struct ucsi_connector *con, u64 attachment, bool host,
		    bool *swapped)
{
	enum usb_role target = host ? USB_ROLE_HOST : USB_ROLE_DEVICE;
	enum typec_data_role role = host ? TYPEC_HOST : TYPEC_DEVICE;
	struct qcom_mipps_port state;
	unsigned long timeout;
	u64 command;
	int ret;

	drain_port_event(con);
	mutex_lock(&con->lock);
	if (test_bit(EVENT_PENDING, &con->ucsi->flags)) {
		ret = -EAGAIN;
		goto out;
	}
	ret = snapshot(con, attachment, &state);
	if (ret)
		goto out;
	if (host && state.usb_data) {
		ret = -EBUSY;
		goto out;
	}
	if (!con->usb_role_sw) {
		ret = -ENODEV;
		goto out;
	}
	if (state.host != host) {
		if (host) {
			ret = check_udc_idle(con);
			if (ret)
				goto out;
		}
		command = UCSI_SET_UOR | UCSI_CONNECTOR_NUMBER(con->num) |
			  UCSI_SET_UOR_ROLE(role) | UCSI_SET_UOR_ACCEPT_ROLE_SWAPS;
		/* Even a lost command completion may have reached the partner. */
		if (swapped)
			*swapped = true;
		ret = ucsi_send_command(con->ucsi, command, NULL, 0);
		if (ret < 0)
			goto out;
	}

	timeout = jiffies + msecs_to_jiffies(UCSI_SWAP_TIMEOUT_MS);
	for (;;) {
		ret = snapshot(con, attachment, &state);
		if (ret)
			break;
		if (state.host == host &&
		    usb_role_switch_get_role(con->usb_role_sw) == target)
			break;
		if (time_after_eq(jiffies, timeout)) {
			ret = -ETIMEDOUT;
			break;
		}
		mutex_unlock(&con->lock);
		msleep(20);
		mutex_lock(&con->lock);
	}
out:
	mutex_unlock(&con->lock);
	return ret;
}

static int change_role(struct device *glink, u64 attachment, bool host,
		       bool *swapped)
{
	struct ucsi_connector *con;
	int ret = -ENOTCONN;

	if (!attachment)
		return -EINVAL;
	down_read(&port_lifetime);
	con = port_for(glink);
	if (con) {
		mutex_lock(&role_lock);
		ret = set_role(con, attachment, host, swapped);
		mutex_unlock(&role_lock);
	}
	up_read(&port_lifetime);
	return ret;
}

int qcom_mipps_port_host(struct device *glink, u64 attachment, bool *swapped)
{
	*swapped = false;

	if (pm_suspend_target_state != PM_SUSPEND_ON)
		return -EBUSY;

	return change_role(glink, attachment, true, swapped);
}
EXPORT_SYMBOL_GPL(qcom_mipps_port_host);

int qcom_mipps_port_restore(struct device *glink, u64 attachment)
{
	return change_role(glink, attachment, false, NULL);
}
EXPORT_SYMBOL_GPL(qcom_mipps_port_restore);

int qcom_mipps_port_run(struct device *glink, u64 attachment,
			int (*fn)(void *), void *data)
{
	struct qcom_mipps_port state;
	struct ucsi_connector *con;
	int ret = -ENOTCONN;

	if (!attachment)
		return -EINVAL;
	if (pm_suspend_target_state != PM_SUSPEND_ON)
		return -EBUSY;
	down_read(&port_lifetime);
	con = port_for(glink);
	if (con) {
		mutex_lock(&role_lock);
		drain_port_event(con);
		mutex_lock(&con->lock);
		ret = snapshot(con, attachment, &state);
		if (!ret && state.usb_data)
			ret = -EBUSY;
		if (!ret && (test_bit(EVENT_PENDING, &con->ucsi->flags) ||
			     !state.host || !con->usb_role_sw ||
		    usb_role_switch_get_role(con->usb_role_sw) != USB_ROLE_HOST))
			ret = -EAGAIN;
		if (!ret)
			ret = fn(data);
		mutex_unlock(&con->lock);
		mutex_unlock(&role_lock);
	}
	up_read(&port_lifetime);
	return ret;
}
EXPORT_SYMBOL_GPL(qcom_mipps_port_run);
