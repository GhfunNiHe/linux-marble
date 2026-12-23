// SPDX-License-Identifier: GPL-2.0-only
/* Giantec GT9764 lens actuator on the Ofilm OV64B40 module. */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-async.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>

#define GT9764_CONTROL		CCI_REG8(0x02)
#define GT9764_POSITION		CCI_REG16(0x03)
#define GT9764_MODE		CCI_REG8(0x06)
#define GT9764_TIMING		CCI_REG8(0x07)
#define GT9764_FOCUS_MAX	1023
#define GT9764_FOCUS_DEFAULT	370

struct gt9764 {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *focus;
	struct regulator *vio;
	struct regulator *vdd;
	struct regmap *regmap;
	bool powered;
};

static struct gt9764 *gt9764_from_dev(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);

	return container_of(sd, struct gt9764, sd);
}

static int gt9764_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct gt9764 *vcm = container_of(ctrl->handler, struct gt9764, ctrls);

	/* The control value is cached while the sensor is stopped. */
	if (!vcm->powered)
		return 0;

	return cci_write(vcm->regmap, GT9764_POSITION, ctrl->val, NULL);
}

static const struct v4l2_ctrl_ops gt9764_ctrl_ops = {
	.s_ctrl = gt9764_set_ctrl,
};

static int gt9764_power_off(struct gt9764 *vcm)
{
	int ret = regulator_disable(vcm->vdd);
	int vio_ret = 0;

	fsleep(1000);
	if (vcm->vio)
		vio_ret = regulator_disable(vcm->vio);

	return ret ? ret : vio_ret;
}

static int gt9764_suspend(struct device *dev)
{
	struct gt9764 *vcm = gt9764_from_dev(dev);
	int ret;

	v4l2_ctrl_lock(vcm->focus);
	/* A failed sleep command must not prevent removal of the supply. */
	cci_write(vcm->regmap, GT9764_POSITION, 512, NULL);
	fsleep(100);
	ret = gt9764_power_off(vcm);
	if (!ret)
		vcm->powered = false;
	v4l2_ctrl_unlock(vcm->focus);
	return ret;
}

static int gt9764_resume(struct device *dev)
{
	struct gt9764 *vcm = gt9764_from_dev(dev);
	int focus, ret;

	v4l2_ctrl_lock(vcm->focus);
	if (vcm->vio) {
		ret = regulator_enable(vcm->vio);
		if (ret)
			goto unlock;
	}
	ret = regulator_enable(vcm->vdd);
	if (ret) {
		if (vcm->vio) {
			int vio_ret = regulator_disable(vcm->vio);

			if (vio_ret)
				dev_err(dev, "failed to roll back VIO: %d\n",
					vio_ret);
		}
		goto unlock;
	}
	fsleep(10000);

	/* Startup sequence from marble_ofilm_ov64b40_wide_i, in DAC codes. */
	cci_write(vcm->regmap, GT9764_CONTROL, 0x02, &ret);
	fsleep(1000);
	cci_write(vcm->regmap, GT9764_MODE, 0x40, &ret);
	fsleep(100);
	cci_write(vcm->regmap, GT9764_TIMING, 0x06, &ret);
	fsleep(100);
	cci_write(vcm->regmap, GT9764_POSITION, 430, &ret);
	fsleep(20000);
	cci_write(vcm->regmap, GT9764_POSITION, GT9764_FOCUS_DEFAULT, &ret);

	/* Restore a previously selected focus after the lens has settled. */
	focus = vcm->focus->cur.val;
	if (focus != GT9764_FOCUS_DEFAULT)
		cci_write(vcm->regmap, GT9764_POSITION, focus, &ret);
	if (ret)
		gt9764_power_off(vcm);
	else
		vcm->powered = true;

unlock:
	v4l2_ctrl_unlock(vcm->focus);
	return ret;
}

static const struct v4l2_subdev_ops gt9764_ops = { };

static void gt9764_disable(struct device *dev)
{
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		gt9764_suspend(dev);
}

static int gt9764_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gt9764 *vcm;
	int ret;

	vcm = devm_kzalloc(dev, sizeof(*vcm), GFP_KERNEL);
	if (!vcm)
		return -ENOMEM;

	vcm->regmap = devm_cci_regmap_init_i2c(client, 8);
	if (IS_ERR(vcm->regmap))
		return PTR_ERR(vcm->regmap);

	vcm->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(vcm->vdd))
		return dev_err_probe(dev, PTR_ERR(vcm->vdd), "failed to get VDD\n");

	vcm->vio = devm_regulator_get_optional(dev, "vio");
	if (IS_ERR(vcm->vio)) {
		if (PTR_ERR(vcm->vio) == -ENODEV)
			vcm->vio = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(vcm->vio), "failed to get VIO\n");
	}

	v4l2_i2c_subdev_init(&vcm->sd, client, &gt9764_ops);
	vcm->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	vcm->sd.entity.function = MEDIA_ENT_F_LENS;
	ret = media_entity_pads_init(&vcm->sd.entity, 0, NULL);
	if (ret)
		return ret;

	v4l2_ctrl_handler_init(&vcm->ctrls, 1);
	vcm->focus = v4l2_ctrl_new_std(&vcm->ctrls, &gt9764_ctrl_ops,
				       V4L2_CID_FOCUS_ABSOLUTE, 0, GT9764_FOCUS_MAX,
				       1, GT9764_FOCUS_DEFAULT);
	ret = vcm->ctrls.error;
	if (ret)
		goto err_cleanup;
	vcm->sd.ctrl_handler = &vcm->ctrls;

	if (!IS_ENABLED(CONFIG_PM)) {
		ret = gt9764_resume(dev);
		if (ret)
			goto err_cleanup;
	}

	pm_runtime_enable(dev);
	ret = v4l2_async_register_subdev(&vcm->sd);
	if (!ret)
		return 0;

	gt9764_disable(dev);
err_cleanup:
	v4l2_ctrl_handler_free(&vcm->ctrls);
	media_entity_cleanup(&vcm->sd.entity);
	return ret;
}

static void gt9764_remove(struct i2c_client *client)
{
	struct gt9764 *vcm = gt9764_from_dev(&client->dev);

	v4l2_async_unregister_subdev(&vcm->sd);
	gt9764_disable(&client->dev);
	v4l2_ctrl_handler_free(&vcm->ctrls);
	media_entity_cleanup(&vcm->sd.entity);
}

static DEFINE_RUNTIME_DEV_PM_OPS(gt9764_pm_ops, gt9764_suspend,
				 gt9764_resume, NULL);

static const struct of_device_id gt9764_of_match[] = {
	{ .compatible = "giantec,gt9764" },
	{ }
};
MODULE_DEVICE_TABLE(of, gt9764_of_match);

static struct i2c_driver gt9764_driver = {
	.driver = {
		.name = "gt9764",
		.of_match_table = gt9764_of_match,
		.pm = pm_ptr(&gt9764_pm_ops),
	},
	.probe = gt9764_probe,
	.remove = gt9764_remove,
};
module_i2c_driver(gt9764_driver);

MODULE_DESCRIPTION("Giantec GT9764 lens actuator driver");
MODULE_LICENSE("GPL");
