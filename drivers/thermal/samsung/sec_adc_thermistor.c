// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos board ADC thermistor thermal zone driver
 *
 * Reads raw Exynos ADC channels via the IIO consumer API and linearly
 * interpolates board thermistor lookup tables (NTC or PTC) into standard
 * Linux thermal zones (millidegrees Celsius).
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/iio/consumer.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/thermal.h>

#define SEC_ADC_THERM_SAMPLES	5

struct sec_adc_therm_entry {
	int adc;
	int temp; /* 0.1 degC units */
};

struct sec_adc_therm_info {
	struct device *dev;
	struct iio_channel *chan;
	struct thermal_zone_device *tz;
	const char *name;
	struct sec_adc_therm_entry *table;
	int table_size;
};

static int sec_adc_therm_parse_dt(struct device *dev,
				  struct sec_adc_therm_info *info)
{
	struct device_node *np = dev->of_node;
	int adc_cnt, temp_cnt, i, ret;
	u32 adc_val, temp_val;

	if (!np)
		return -ENODEV;

	adc_cnt = of_property_count_elems_of_size(np, "adc_array", sizeof(u32));
	temp_cnt = of_property_count_elems_of_size(np, "temp_array", sizeof(u32));
	if (adc_cnt < 2 || temp_cnt < 2 || adc_cnt != temp_cnt) {
		dev_err(dev, "invalid thermistor table sizes (adc=%d, temp=%d)\n",
			adc_cnt, temp_cnt);
		return -EINVAL;
	}

	info->table = devm_kcalloc(dev, adc_cnt, sizeof(*info->table),
				   GFP_KERNEL);
	if (!info->table)
		return -ENOMEM;

	for (i = 0; i < adc_cnt; i++) {
		ret = of_property_read_u32_index(np, "adc_array", i, &adc_val);
		if (ret)
			return ret;
		ret = of_property_read_u32_index(np, "temp_array", i, &temp_val);
		if (ret)
			return ret;

		info->table[i].adc = (int)adc_val;
		info->table[i].temp = (s32)temp_val;

		if (i > 0 && info->table[i].adc <= info->table[i - 1].adc) {
			dev_err(dev, "adc_array must be strictly ascending at %d\n",
				i);
			return -EINVAL;
		}
	}

	info->table_size = adc_cnt;
	return 0;
}

static int sec_adc_therm_read_raw(struct sec_adc_therm_info *info, int *raw)
{
	int val, adc_min = 0, adc_max = 0, adc_total = 0;
	int i, ret;

	for (i = 0; i < SEC_ADC_THERM_SAMPLES; i++) {
		ret = iio_read_channel_raw(info->chan, &val);
		if (ret < 0)
			return ret;

		if (i == 0) {
			adc_min = val;
			adc_max = val;
		} else {
			if (val < adc_min)
				adc_min = val;
			else if (val > adc_max)
				adc_max = val;
		}
		adc_total += val;
	}

	*raw = (adc_total - adc_min - adc_max) / (SEC_ADC_THERM_SAMPLES - 2);
	return 0;
}

static int sec_adc_therm_convert_temp(const struct sec_adc_therm_info *info,
				      int adc)
{
	const struct sec_adc_therm_entry *tbl = info->table;
	int low = 0;
	int high = info->table_size - 1;
	int t_hi, t_lo, a_hi, a_lo;
	s64 num;

	if (adc <= tbl[0].adc)
		return tbl[0].temp * 100;
	if (adc >= tbl[high].adc)
		return tbl[high].temp * 100;

	while (low <= high) {
		int mid = low + (high - low) / 2;

		if (tbl[mid].adc > adc)
			high = mid - 1;
		else if (tbl[mid].adc < adc)
			low = mid + 1;
		else
			return tbl[mid].temp * 100;
	}

	/*
	 * After binary search exits, high == low - 1 and:
	 *   tbl[high].adc < adc < tbl[low].adc.
	 * Works identically for NTC (descending temp) and PTC (ascending temp).
	 */
	a_hi = tbl[high].adc;
	a_lo = tbl[low].adc;
	t_hi = tbl[high].temp * 100;
	t_lo = tbl[low].temp * 100;

	num = (s64)(t_lo - t_hi) * (adc - a_hi);
	return t_hi + (int)div_s64(num, a_lo - a_hi);
}

static int sec_adc_therm_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct sec_adc_therm_info *info = tz->devdata;
	int adc, ret;

	ret = sec_adc_therm_read_raw(info, &adc);
	if (ret < 0)
		return ret;

	*temp = sec_adc_therm_convert_temp(info, adc);
	return 0;
}

static struct thermal_zone_device_ops sec_adc_therm_tz_ops = {
	.get_temp = sec_adc_therm_get_temp,
};

static int sec_adc_therm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sec_adc_therm_info *info;
	const char *name;
	int ret;

	name = of_device_get_match_data(dev);
	if (!name)
		return -EINVAL;

	info = devm_kzalloc(dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	info->dev = dev;
	info->name = name;

	info->chan = devm_iio_channel_get(dev, NULL);
	if (IS_ERR(info->chan)) {
		ret = PTR_ERR(info->chan);
		if (ret != -EPROBE_DEFER)
			dev_err(dev, "failed to get IIO channel: %d\n", ret);
		return ret;
	}

	ret = sec_adc_therm_parse_dt(dev, info);
	if (ret)
		return ret;

	info->tz = thermal_zone_device_register(info->name, 0, 0, info,
						&sec_adc_therm_tz_ops, NULL,
						0, 0);
	if (IS_ERR(info->tz)) {
		ret = PTR_ERR(info->tz);
		dev_err(dev, "failed to register thermal zone %s: %d\n",
			info->name, ret);
		return ret;
	}

	thermal_zone_device_enable(info->tz);
	platform_set_drvdata(pdev, info);

	dev_info(dev, "registered thermal zone %s (%d entries)\n",
		 info->name, info->table_size);
	return 0;
}

static int sec_adc_therm_remove(struct platform_device *pdev)
{
	struct sec_adc_therm_info *info = platform_get_drvdata(pdev);

	thermal_zone_device_unregister(info->tz);
	return 0;
}

static const struct of_device_id sec_adc_therm_of_match[] = {
	{ .compatible = "samsung,sec-ap-thermistor", .data = "sec-ap-thermistor" },
	{ .compatible = "samsung,sec-pa-thermistor", .data = "sec-pa-thermistor" },
	{ .compatible = "samsung,sec-bk-thermistor", .data = "sec-bk-thermistor" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_adc_therm_of_match);

static struct platform_driver sec_adc_therm_driver = {
	.driver = {
		.name = "sec-adc-thermistor",
		.of_match_table = sec_adc_therm_of_match,
	},
	.probe = sec_adc_therm_probe,
	.remove = sec_adc_therm_remove,
};
module_platform_driver(sec_adc_therm_driver);

MODULE_DESCRIPTION("Samsung Exynos board ADC thermistor thermal zone driver");
MODULE_LICENSE("GPL v2");
