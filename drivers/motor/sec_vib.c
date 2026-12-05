// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung DC Vibrator driver (self-contained timed_output sysfs ABI for 5.10)
 *
 * Ported from Samsung Exynos7904 4.4 drivers/motor/sec_vib.c.
 * Exposes /sys/devices/virtual/timed_output/vibrator/enable (and class symlink
 * /sys/class/timed_output/vibrator/enable) for Samsung AIDL Vibrator HAL.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio.h>
#include <linux/hrtimer.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define SEC_VIB_NAME			"sec_vib"
#define SEC_VIB_DEFAULT_MAX_TIMEOUT	10000

#define INTERNAL_LDO	0
#define EXTERNAL_LDO	1

struct sec_vib_drvdata {
	struct device *dev;
	struct device *vib_dev;
	struct regulator *regulator;
	struct hrtimer timer;
	struct workqueue_struct *workqueue;
	struct work_struct work;
	struct mutex sysfs_lock;
	struct mutex work_lock;
	spinlock_t lock;
	bool desired_on;
	bool running;
	u32 max_timeout;
	u32 ldo_type;
	int gpio_ldo_en;
};

static struct class *sec_vib_class;

static int sec_vib_vdd_en(struct sec_vib_drvdata *ddata, bool en)
{
	int ret = 0;

	if (ddata->ldo_type == INTERNAL_LDO) {
		if (en)
			ret = regulator_enable(ddata->regulator);
		else
			ret = regulator_disable(ddata->regulator);
	} else if (ddata->ldo_type == EXTERNAL_LDO) {
		/*
		 * Stock 4.4 sec_vib.c drives the external LDO enable pin with
		 * legacy raw gpio_direction_output(gpio, 1/0), ignoring the
		 * active-low flag cell in wisdom DT (<&gpg1 2 1>). Preserve
		 * raw active-high drive so the motor is not stuck on at boot.
		 */
		ret = gpio_direction_output(ddata->gpio_ldo_en, en ? 1 : 0);
	}

	if (ret)
		dev_err(ddata->dev, "failed to %s vibrator power: %d\n",
			en ? "enable" : "disable", ret);

	return ret;
}

static enum hrtimer_restart sec_vib_timer_func(struct hrtimer *timer)
{
	struct sec_vib_drvdata *ddata =
		container_of(timer, struct sec_vib_drvdata, timer);
	unsigned long flags;

	spin_lock_irqsave(&ddata->lock, flags);
	ddata->desired_on = false;
	spin_unlock_irqrestore(&ddata->lock, flags);

	queue_work(ddata->workqueue, &ddata->work);
	return HRTIMER_NORESTART;
}

static void sec_vib_work(struct work_struct *work)
{
	struct sec_vib_drvdata *ddata =
		container_of(work, struct sec_vib_drvdata, work);
	unsigned long flags;
	bool enable;

	mutex_lock(&ddata->work_lock);

	spin_lock_irqsave(&ddata->lock, flags);
	enable = ddata->desired_on;
	spin_unlock_irqrestore(&ddata->lock, flags);

	dev_dbg(ddata->dev, "work: enable=%d running=%d\n",
		enable, ddata->running);

	if (enable) {
		if (!ddata->running && !sec_vib_vdd_en(ddata, true))
			ddata->running = true;
	} else {
		if (ddata->running && !sec_vib_vdd_en(ddata, false))
			ddata->running = false;
	}

	mutex_unlock(&ddata->work_lock);
}

static void sec_vib_stop(struct sec_vib_drvdata *ddata)
{
	unsigned long flags;

	mutex_lock(&ddata->sysfs_lock);
	hrtimer_cancel(&ddata->timer);

	spin_lock_irqsave(&ddata->lock, flags);
	ddata->desired_on = false;
	spin_unlock_irqrestore(&ddata->lock, flags);
	mutex_unlock(&ddata->sysfs_lock);

	cancel_work_sync(&ddata->work);

	mutex_lock(&ddata->work_lock);
	if (ddata->running) {
		sec_vib_vdd_en(ddata, false);
		ddata->running = false;
	} else if (ddata->ldo_type == EXTERNAL_LDO) {
		gpio_direction_output(ddata->gpio_ldo_en, 0);
	}
	mutex_unlock(&ddata->work_lock);
}

static ssize_t enable_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct sec_vib_drvdata *ddata = dev_get_drvdata(dev);
	s64 remaining_ms = 0;

	if (hrtimer_active(&ddata->timer)) {
		ktime_t rem = hrtimer_get_remaining(&ddata->timer);

		remaining_ms = ktime_to_ms(rem);
		if (remaining_ms < 0)
			remaining_ms = 0;
	}

	return scnprintf(buf, PAGE_SIZE, "%lld\n", remaining_ms);
}

static ssize_t enable_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct sec_vib_drvdata *ddata = dev_get_drvdata(dev);
	unsigned long flags;
	int value;
	int ret;

	ret = kstrtoint(buf, 10, &value);
	if (ret)
		return ret;

	dev_dbg(ddata->dev, "enable_store: timeout=%d ms\n", value);

	mutex_lock(&ddata->sysfs_lock);
	hrtimer_cancel(&ddata->timer);

	if (value > 0) {
		if ((u32)value > ddata->max_timeout)
			value = (int)ddata->max_timeout;

		spin_lock_irqsave(&ddata->lock, flags);
		ddata->desired_on = true;
		hrtimer_start(&ddata->timer, ms_to_ktime(value),
			      HRTIMER_MODE_REL);
		spin_unlock_irqrestore(&ddata->lock, flags);
	} else {
		spin_lock_irqsave(&ddata->lock, flags);
		ddata->desired_on = false;
		spin_unlock_irqrestore(&ddata->lock, flags);
	}

	queue_work(ddata->workqueue, &ddata->work);
	mutex_unlock(&ddata->sysfs_lock);

	return count;
}

static DEVICE_ATTR(enable, 0664, enable_show, enable_store);

static struct attribute *sec_vib_attrs[] = {
	&dev_attr_enable.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sec_vib);

static int sec_vib_parse_dt(struct platform_device *pdev,
			    struct sec_vib_drvdata *ddata)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	struct device_node *child = NULL;
	struct device_node *dt_node;
	const char *regulator_name = NULL;
	int gpio;
	int ret;

	if (!node)
		return -ENODEV;

	child = of_get_next_child(node, NULL);
	dt_node = child ? child : node;

	if (of_property_read_u32(dt_node, "sec_vib,max_timeout",
				 &ddata->max_timeout) ||
	    ddata->max_timeout == 0)
		ddata->max_timeout = SEC_VIB_DEFAULT_MAX_TIMEOUT;

	ret = of_property_read_u32(dt_node, "sec_vib,ldo_type",
				   &ddata->ldo_type);
	if (ret) {
		dev_err(dev, "missing sec_vib,ldo_type property\n");
		goto out;
	}

	if (ddata->ldo_type == INTERNAL_LDO) {
		ret = of_property_read_string(dt_node, "sec_vib,regulator",
					      &regulator_name);
		if (ret) {
			dev_err(dev, "missing sec_vib,regulator property\n");
			goto out;
		}
		ddata->regulator = regulator_get(NULL, regulator_name);
		if (IS_ERR(ddata->regulator)) {
			ret = PTR_ERR(ddata->regulator);
			ddata->regulator = NULL;
			dev_err(dev, "failed to get regulator %s: %d\n",
				regulator_name, ret);
			goto out;
		}
	} else if (ddata->ldo_type == EXTERNAL_LDO) {
		gpio = of_get_named_gpio(dt_node, "sec_vib,ldo_en", 0);
		if (gpio == -EPROBE_DEFER) {
			ret = -EPROBE_DEFER;
			goto out;
		}
		if (!gpio_is_valid(gpio)) {
			ret = gpio < 0 ? gpio : -EINVAL;
			dev_err(dev, "invalid sec_vib,ldo_en gpio: %d\n", gpio);
			goto out;
		}
		ret = devm_gpio_request_one(dev, gpio, GPIOF_OUT_INIT_LOW,
					    "mot_ldo_en");
		if (ret) {
			dev_err(dev, "failed to request gpio %d: %d\n",
				gpio, ret);
			goto out;
		}
		ddata->gpio_ldo_en = gpio;
	} else {
		dev_err(dev, "unsupported sec_vib,ldo_type: %u\n",
			ddata->ldo_type);
		ret = -EINVAL;
		goto out;
	}

	ret = 0;
out:
	of_node_put(child);
	return ret;
}

static int sec_vib_probe(struct platform_device *pdev)
{
	struct sec_vib_drvdata *ddata;
	int ret;

	if (!sec_vib_class)
		return -ENODEV;

	ddata = devm_kzalloc(&pdev->dev, sizeof(*ddata), GFP_KERNEL);
	if (!ddata)
		return -ENOMEM;

	ddata->dev = &pdev->dev;
	ddata->gpio_ldo_en = -EINVAL;

	ret = sec_vib_parse_dt(pdev, ddata);
	if (ret)
		return ret;

	mutex_init(&ddata->sysfs_lock);
	mutex_init(&ddata->work_lock);
	spin_lock_init(&ddata->lock);
	hrtimer_init(&ddata->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	ddata->timer.function = sec_vib_timer_func;

	ddata->workqueue = alloc_ordered_workqueue("sec_vib_work", 0);
	if (!ddata->workqueue) {
		ret = -ENOMEM;
		goto err_regulator;
	}
	INIT_WORK(&ddata->work, sec_vib_work);

	/*
	 * Parent MUST be NULL so the device lives under
	 * /sys/devices/virtual/timed_output/vibrator and matches the stock
	 * AOSP/Lineage sysfs_vibrator genfscon rule.
	 */
	ddata->vib_dev = device_create_with_groups(sec_vib_class, NULL,
						   MKDEV(0, 0), ddata,
						   sec_vib_groups, "vibrator");
	if (IS_ERR(ddata->vib_dev)) {
		ret = PTR_ERR(ddata->vib_dev);
		dev_err(&pdev->dev, "failed to create timed_output device: %d\n",
			ret);
		goto err_wq;
	}

	platform_set_drvdata(pdev, ddata);
	dev_info(&pdev->dev,
		 "vibrator ready (ldo_type=%u, max_timeout=%u ms)\n",
		 ddata->ldo_type, ddata->max_timeout);
	return 0;

err_wq:
	destroy_workqueue(ddata->workqueue);
err_regulator:
	if (ddata->ldo_type == INTERNAL_LDO && ddata->regulator)
		regulator_put(ddata->regulator);
	return ret;
}

static int sec_vib_remove(struct platform_device *pdev)
{
	struct sec_vib_drvdata *ddata = platform_get_drvdata(pdev);

	device_unregister(ddata->vib_dev);
	sec_vib_stop(ddata);
	destroy_workqueue(ddata->workqueue);
	if (ddata->ldo_type == INTERNAL_LDO && ddata->regulator)
		regulator_put(ddata->regulator);
	return 0;
}

static void sec_vib_shutdown(struct platform_device *pdev)
{
	struct sec_vib_drvdata *ddata = platform_get_drvdata(pdev);

	if (ddata)
		sec_vib_stop(ddata);
}

static int __maybe_unused sec_vib_suspend(struct device *dev)
{
	struct sec_vib_drvdata *ddata = dev_get_drvdata(dev);

	if (ddata)
		sec_vib_stop(ddata);
	return 0;
}

static SIMPLE_DEV_PM_OPS(sec_vib_pm_ops, sec_vib_suspend, NULL);

static const struct of_device_id sec_vib_dt_ids[] = {
	{ .compatible = "sec_vib" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_vib_dt_ids);

static struct platform_driver sec_vib_driver = {
	.probe		= sec_vib_probe,
	.remove		= sec_vib_remove,
	.shutdown	= sec_vib_shutdown,
	.driver		= {
		.name		= SEC_VIB_NAME,
		.pm		= &sec_vib_pm_ops,
		.of_match_table	= of_match_ptr(sec_vib_dt_ids),
	},
};

static int __init sec_vib_init(void)
{
	int ret;

	sec_vib_class = class_create(THIS_MODULE, "timed_output");
	if (IS_ERR(sec_vib_class)) {
		ret = PTR_ERR(sec_vib_class);
		sec_vib_class = NULL;
		return ret;
	}

	ret = platform_driver_register(&sec_vib_driver);
	if (ret) {
		class_destroy(sec_vib_class);
		sec_vib_class = NULL;
		return ret;
	}

	return 0;
}
module_init(sec_vib_init);

static void __exit sec_vib_exit(void)
{
	platform_driver_unregister(&sec_vib_driver);
	class_destroy(sec_vib_class);
	sec_vib_class = NULL;
}
module_exit(sec_vib_exit);

MODULE_AUTHOR("Samsung Electronics");
MODULE_DESCRIPTION("Samsung DC Vibrator driver");
MODULE_LICENSE("GPL v2");
