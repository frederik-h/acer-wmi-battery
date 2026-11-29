// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * acer-wmi-battery-probe: READ-ONLY probe for the Acer battery health WMI
 * interface (GUID 79772EC5-04B1-4BFD-843C-61E7F77B6CC9).
 *
 * Purpose: verify on a not-yet-supported model (Aspire A315-58) that the
 * firmware answers the two known query methods with sane data, before any
 * write path is ever enabled.
 *
 * What it does, exactly once at bind time:
 *   - WMI method 20 (GetBatteryHealthControlStatus), the query used by
 *     Acer Care Center: input {BatteryNo=1, FunctionQuery=1, 0, 0}
 *   - WMI method 19 (GetBatteryInformation), index 0x8 (SBS Temperature)
 *     for battery 1
 * It logs the raw returned bytes and the decoded fields, and exposes the
 * cached results as read-only sysfs attributes.
 *
 * What it never does:
 *   - call method 21 (SetBatteryHealthControl) or any other method ID
 *   - re-query the firmware from sysfs reads
 *   - write anything to ACPI, EC or firmware
 */

#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <linux/wmi.h>

#define ACER_BATTERY_GUID	"79772EC5-04B1-4BFD-843C-61E7F77B6CC9"

#define METHOD_GET_BATTERY_INFO		19
#define METHOD_GET_HEALTH_STATUS	20

#define ACER_BATTERY_INDEX	0x1
#define SBS_TEMPERATURE		0x8

#define FUNC_HEALTH		BIT(0)
#define FUNC_CALIBRATION	BIT(1)

#define STATUS_LEN		8
#define INFO_LEN		4

struct health_status_in {
	u8 battery_no;
	u8 function_query;
	u8 reserved[2];
} __packed;

struct health_status_out {
	u8 function_list;
	u8 ret[2];
	u8 function_status[5];
} __packed;

struct probe_priv {
	bool status_ok;
	struct health_status_out status;
	bool temp_ok;
	u32 temp_raw;
};

/*
 * Evaluate a method and copy exactly @len bytes of a buffer result.
 * Every deviation (no object, wrong type, wrong length) is reported and
 * treated as failure; nothing is read before the length is checked.
 */
static int probe_call(struct wmi_device *wdev, u32 method, const void *in,
		      size_t in_len, void *out, size_t len)
{
	struct acpi_buffer input = { in_len, (void *)in };
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *obj;
	acpi_status status;
	int ret = 0;

	status = wmidev_evaluate_method(wdev, 0, method, &input, &output);
	if (ACPI_FAILURE(status)) {
		dev_warn(&wdev->dev, "method %u: evaluation failed: %s\n",
			 method, acpi_format_exception(status));
		return -EIO;
	}

	obj = output.pointer;
	if (!obj) {
		dev_warn(&wdev->dev, "method %u: no return object\n", method);
		return -ENODATA;
	}

	if (obj->type != ACPI_TYPE_BUFFER) {
		dev_warn(&wdev->dev, "method %u: unexpected object type %u\n",
			 method, obj->type);
		ret = -EPROTO;
		goto out;
	}

	dev_info(&wdev->dev, "method %u: returned %u bytes: %*ph\n", method,
		 obj->buffer.length, min_t(u32, obj->buffer.length, 64),
		 obj->buffer.pointer);

	if (obj->buffer.length != len) {
		dev_warn(&wdev->dev, "method %u: expected %zu bytes\n", method,
			 len);
		ret = -EPROTO;
		goto out;
	}

	memcpy(out, obj->buffer.pointer, len);
out:
	kfree(obj);
	return ret;
}

static void probe_health_status(struct wmi_device *wdev,
				struct probe_priv *priv)
{
	const struct health_status_in in = {
		.battery_no = ACER_BATTERY_INDEX,
		.function_query = 0x1,
	};
	struct health_status_out *s = &priv->status;
	u8 buf[STATUS_LEN];

	static_assert(sizeof(*s) == STATUS_LEN);

	if (probe_call(wdev, METHOD_GET_HEALTH_STATUS, &in, sizeof(in), buf,
		       sizeof(buf)))
		return;

	memcpy(s, buf, sizeof(*s));
	priv->status_ok = true;

	dev_info(&wdev->dev,
		 "health status: function_list=0x%02x return=0x%02x%02x status=[%*ph]\n",
		 s->function_list, s->ret[1], s->ret[0],
		 (int)sizeof(s->function_status), s->function_status);
	dev_info(&wdev->dev, "health mode: %s\n",
		 !(s->function_list & FUNC_HEALTH) ? "not supported" :
		 s->function_status[0] ? "supported, ENABLED" :
					 "supported, disabled");
	dev_info(&wdev->dev, "calibration mode: %s\n",
		 !(s->function_list & FUNC_CALIBRATION) ? "not supported" :
		 s->function_status[1] ? "supported, ACTIVE" :
					 "supported, inactive");
	if (s->ret[0] || s->ret[1])
		dev_warn(&wdev->dev,
			 "firmware return code is non-zero; results may be invalid\n");
}

static void probe_temperature(struct wmi_device *wdev, struct probe_priv *priv)
{
	const u32 in[2] = { SBS_TEMPERATURE, ACER_BATTERY_INDEX };
	u8 buf[INFO_LEN];

	if (probe_call(wdev, METHOD_GET_BATTERY_INFO, in, sizeof(in), buf,
		       sizeof(buf)))
		return;

	priv->temp_raw = get_unaligned_le32(buf);
	priv->temp_ok = true;

	/* SBS Temperature is in 0.1 K. */
	if (priv->temp_raw <= U16_MAX && priv->temp_raw >= 2731)
		dev_info(&wdev->dev, "battery temperature: raw=%u -> %u.%u C\n",
			 priv->temp_raw, (priv->temp_raw - 2731) / 10,
			 (priv->temp_raw - 2731) % 10);
	else
		dev_warn(&wdev->dev,
			 "battery temperature: raw=%u is out of the plausible range\n",
			 priv->temp_raw);
}

static ssize_t raw_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct probe_priv *priv = dev_get_drvdata(dev);

	if (!priv->status_ok)
		return -ENODATA;

	return sysfs_emit(buf, "%*ph\n", (int)sizeof(priv->status),
			  &priv->status);
}
static DEVICE_ATTR_RO(raw_status);

static ssize_t health_mode_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct probe_priv *priv = dev_get_drvdata(dev);

	if (!priv->status_ok)
		return -ENODATA;
	if (!(priv->status.function_list & FUNC_HEALTH))
		return -EOPNOTSUPP;

	return sysfs_emit(buf, "%d\n", !!priv->status.function_status[0]);
}
static DEVICE_ATTR_RO(health_mode);

static ssize_t temperature_raw_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct probe_priv *priv = dev_get_drvdata(dev);

	if (!priv->temp_ok)
		return -ENODATA;

	return sysfs_emit(buf, "%u\n", priv->temp_raw);
}
static DEVICE_ATTR_RO(temperature_raw);

static struct attribute *probe_attrs[] = {
	&dev_attr_raw_status.attr,
	&dev_attr_health_mode.attr,
	&dev_attr_temperature_raw.attr,
	NULL
};
ATTRIBUTE_GROUPS(probe);

static int acer_battery_probe(struct wmi_device *wdev, const void *context)
{
	struct probe_priv *priv;

	priv = devm_kzalloc(&wdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	dev_set_drvdata(&wdev->dev, priv);

	dev_info(&wdev->dev, "read-only probe: methods 20 and 19 only, no writes\n");

	probe_health_status(wdev, priv);
	probe_temperature(wdev, priv);

	/* Stay bound even on failure so the logs and sysfs show the result. */
	return 0;
}

static const struct wmi_device_id acer_battery_probe_id_table[] = {
	{ .guid_string = ACER_BATTERY_GUID },
	{ }
};
/*
 * Deliberately NO MODULE_DEVICE_TABLE: this test module must never be
 * auto-loaded by udev, only by an explicit insmod.
 */

static struct wmi_driver acer_battery_probe_driver = {
	.driver = {
		.name = "acer-wmi-battery-probe",
		.dev_groups = probe_groups,
	},
	.id_table = acer_battery_probe_id_table,
	.probe = acer_battery_probe,
	.no_singleton = true,
};
module_wmi_driver(acer_battery_probe_driver);

MODULE_DESCRIPTION("Read-only probe for the Acer battery health WMI interface");
MODULE_LICENSE("GPL");
