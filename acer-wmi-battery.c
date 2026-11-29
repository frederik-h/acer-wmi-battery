/* SPDX-License-Identifier: GPL-2.0-or-later */
/**
 * acer-wmi-battery.c: Acer battery health control driver
 *
 * This is a driver for the WMI battery health control interface found
 * on some Acer laptops.  This interface allows to enable/disable a
 * battery charge limit ("health mode") and to calibrate the battery.
 *
 * Safety rules followed by this driver:
 *  - Only the three known WMI methods (19, 20, 21) are ever called.
 *  - A feature is only exposed if the firmware reports it as available.
 *  - Every returned buffer is type- and length-checked before it is read,
 *    and the firmware return code is checked.
 *  - Every write is verified by reading the state back.
 *  - Nothing is changed unless userspace explicitly asks for it.
 *  - Calibration can only be started if allowed by a module parameter.
 */

#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/version.h>
#include <linux/wmi.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(6,12,0)
#include <asm/unaligned.h>
#else
#include <linux/unaligned.h>
#endif

#define WMI_GUID "79772EC5-04B1-4BFD-843C-61E7F77B6CC9"

#define METHOD_GET_BATTERY_INFO		19
#define METHOD_GET_HEALTH_STATUS	20
#define METHOD_SET_HEALTH_CONTROL	21

/*
 * The Acer OEM software seems to always use this battery index,
 * so we emulate this behaviour to not confuse the underlying firmware.
 *
 * However this also means that we only fully support devices with a
 * single battery for now.
 */
#define ACER_BATTERY_INDEX	0x1

/* Wait up to 10 s for the firmware to become ready at boot. */
#define PROBE_RETRIES		20
#define PROBE_RETRY_MS		500

/* Information index taken from the "Smart Battery Data Specification". */
#define SBS_TEMPERATURE		0x8

enum battery_mode { HEALTH_MODE = BIT(0), CALIBRATION_MODE = BIT(1) };

struct get_battery_health_control_status_input {
	u8 uBatteryNo;
	u8 uFunctionQuery;
	u8 uReserved[2];
} __packed;

struct get_battery_health_control_status_output {
	u8 uFunctionList;
	u8 uReturn[2];
	u8 uFunctionStatus[5];
} __packed;

struct set_battery_health_control_input {
	u8 uBatteryNo;
	u8 uFunctionMask;
	u8 uFunctionStatus;
	u8 uReservedIn[5];
} __packed;

struct set_battery_health_control_output {
	u8 uReturn;
	u8 uReservedOut[3];
} __packed;

struct acer_battery {
	struct wmi_device *wdev;
	struct mutex lock; /* serializes firmware access */
	u8 function_list;
};

static short enable_health_mode = -1;
module_param(enable_health_mode, short, 0444);
MODULE_PARM_DESC(enable_health_mode,
		 "Turn battery health mode on (value > 0) or off (value = 0) when "
		 "the device is bound, if the firmware supports it "
		 "(default value < 0: do not modify existing settings)");

static bool allow_calibration;
module_param(allow_calibration, bool, 0444);
MODULE_PARM_DESC(allow_calibration,
		 "Allow starting/stopping battery calibration through sysfs "
		 "(default: false, calibration_mode is read-only)");

/*
 * Evaluate a WMI method and copy exactly @out_len bytes of its buffer
 * result into @out. Nothing is read from the result before its type and
 * length have been checked.
 */
static int acer_battery_call(struct acer_battery *bat, u32 method,
			     const void *in, size_t in_len,
			     void *out, size_t out_len)
{
	struct acpi_buffer input = { in_len, (void *)in };
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	struct device *dev = &bat->wdev->dev;
	union acpi_object *obj;
	acpi_status status;
	int ret = 0;

	lockdep_assert_held(&bat->lock);

	status = wmidev_evaluate_method(bat->wdev, 0, method, &input, &output);
	if (ACPI_FAILURE(status)) {
		dev_err(dev, "WMI method %u failed: %s\n", method,
			acpi_format_exception(status));
		return -EIO;
	}

	obj = output.pointer;
	if (!obj) {
		dev_err(dev, "WMI method %u returned no object\n", method);
		return -ENODATA;
	}

	if (obj->type != ACPI_TYPE_BUFFER) {
		dev_err(dev, "WMI method %u returned object of type %u\n",
			method, obj->type);
		ret = -EPROTO;
		goto out;
	}

	dev_dbg(dev, "WMI method %u: in %*ph out %*ph\n", method,
		(int)in_len, in, min_t(int, obj->buffer.length, 32),
		obj->buffer.pointer);

	if (obj->buffer.length != out_len) {
		dev_err(dev, "WMI method %u returned %u bytes, expected %zu\n",
			method, obj->buffer.length, out_len);
		ret = -EPROTO;
		goto out;
	}

	memcpy(out, obj->buffer.pointer, out_len);
out:
	kfree(obj);
	return ret;
}

static int acer_battery_get_status(struct acer_battery *bat,
				   struct get_battery_health_control_status_output *ret)
{
	/*
	 * Acer Care Center seems to always call the WMI method with fixed
	 * parameters. This yields information about the availability and
	 * state of both health and calibration mode.
	 */
	const struct get_battery_health_control_status_input params = {
		.uBatteryNo = ACER_BATTERY_INDEX,
		.uFunctionQuery = 0x1,
	};
	int err;

	err = acer_battery_call(bat, METHOD_GET_HEALTH_STATUS, &params,
				sizeof(params), ret, sizeof(*ret));
	if (err)
		return err;

	if (ret->uReturn[0] || ret->uReturn[1]) {
		dev_err(&bat->wdev->dev,
			"battery status query failed with firmware code 0x%02x%02x\n",
			ret->uReturn[1], ret->uReturn[0]);
		return -EIO;
	}

	return 0;
}

static int acer_battery_get_mode(struct acer_battery *bat, u8 mode)
{
	struct get_battery_health_control_status_output ret;
	int err;

	err = acer_battery_get_status(bat, &ret);
	if (err)
		return err;

	switch (mode) {
	case HEALTH_MODE:
		return ret.uFunctionStatus[0] > 0;
	case CALIBRATION_MODE:
		return ret.uFunctionStatus[1] > 0;
	default:
		return -EINVAL;
	}
}

static int acer_battery_set_mode(struct acer_battery *bat, u8 mode, bool on)
{
	const struct set_battery_health_control_input params = {
		.uBatteryNo = ACER_BATTERY_INDEX,
		.uFunctionMask = mode,
		.uFunctionStatus = on,
	};
	struct set_battery_health_control_output ret;
	struct device *dev = &bat->wdev->dev;
	int err, state;

	lockdep_assert_held(&bat->lock);

	if (!(bat->function_list & mode))
		return -EOPNOTSUPP;

	err = acer_battery_call(bat, METHOD_SET_HEALTH_CONTROL, &params,
				sizeof(params), &ret, sizeof(ret));
	if (err)
		return err;

	if (ret.uReturn) {
		dev_err(dev, "setting mode 0x%x failed with firmware code 0x%02x\n",
			mode, ret.uReturn);
		return -EIO;
	}

	/* Do not trust the firmware blindly, read the state back. */
	state = acer_battery_get_mode(bat, mode);
	if (state < 0)
		return state;

	if (state != on) {
		dev_err(dev, "firmware accepted mode 0x%x=%d but reports %d\n",
			mode, on, state);
		return -EIO;
	}

	dev_info(dev, "%s %s\n", on ? "enabled" : "disabled",
		 mode == HEALTH_MODE ? "health mode" : "calibration mode");

	return 0;
}

static ssize_t mode_show(struct device *dev, char *buf, u8 mode)
{
	struct acer_battery *bat = dev_get_drvdata(dev);
	int state;

	mutex_lock(&bat->lock);
	state = acer_battery_get_mode(bat, mode);
	mutex_unlock(&bat->lock);

	if (state < 0)
		return state;

	return sysfs_emit(buf, "%d\n", state);
}

static ssize_t mode_store(struct device *dev, const char *buf, size_t count,
			  u8 mode)
{
	struct acer_battery *bat = dev_get_drvdata(dev);
	bool on;
	int err;

	err = kstrtobool(buf, &on);
	if (err)
		return err;

	mutex_lock(&bat->lock);
	err = acer_battery_set_mode(bat, mode, on);
	mutex_unlock(&bat->lock);

	return err ? err : count;
}

static ssize_t health_mode_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return mode_show(dev, buf, HEALTH_MODE);
}

static ssize_t health_mode_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	return mode_store(dev, buf, count, HEALTH_MODE);
}

static ssize_t calibration_mode_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	return mode_show(dev, buf, CALIBRATION_MODE);
}

static ssize_t calibration_mode_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	return mode_store(dev, buf, count, CALIBRATION_MODE);
}

static ssize_t temperature_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct acer_battery *bat = dev_get_drvdata(dev);
	const u32 args[2] = { SBS_TEMPERATURE, ACER_BATTERY_INDEX };
	u8 out[sizeof(u32)];
	u32 value;
	int err;

	mutex_lock(&bat->lock);
	err = acer_battery_call(bat, METHOD_GET_BATTERY_INFO, args,
				sizeof(args), out, sizeof(out));
	mutex_unlock(&bat->lock);
	if (err)
		return err;

	value = get_unaligned_le32(out);
	if (value > U16_MAX)
		return -ENXIO;

	/* deci-Kelvin to milli-degree Celsius */
	return sysfs_emit(buf, "%d\n", ((int)value - 2731) * 100);
}

static DEVICE_ATTR_RW(health_mode);
static DEVICE_ATTR_RW(calibration_mode);
static DEVICE_ATTR_RO(temperature);

static struct attribute *acer_battery_attrs[] = {
	&dev_attr_health_mode.attr,
	&dev_attr_calibration_mode.attr,
	&dev_attr_temperature.attr,
	NULL
};

static umode_t acer_battery_attr_is_visible(struct kobject *kobj,
					    struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct acer_battery *bat = dev_get_drvdata(dev);

	if (attr == &dev_attr_health_mode.attr)
		return bat->function_list & HEALTH_MODE ? attr->mode : 0;

	if (attr == &dev_attr_calibration_mode.attr) {
		if (!(bat->function_list & CALIBRATION_MODE))
			return 0;
		return allow_calibration ? attr->mode : 0444;
	}

	return attr->mode;
}

static const struct attribute_group acer_battery_group = {
	.attrs = acer_battery_attrs,
	.is_visible = acer_battery_attr_is_visible,
};
__ATTRIBUTE_GROUPS(acer_battery);

static int acer_battery_probe(struct wmi_device *wdev, const void *context)
{
	struct get_battery_health_control_status_output status;
	struct device *dev = &wdev->dev;
	struct acer_battery *bat;
	unsigned int tries;
	int err;

	bat = devm_kzalloc(dev, sizeof(*bat), GFP_KERNEL);
	if (!bat)
		return -ENOMEM;

	bat->wdev = wdev;
	err = devm_mutex_init(dev, &bat->lock);
	if (err)
		return err;
	dev_set_drvdata(dev, bat);

	mutex_lock(&bat->lock);

	/*
	 * Early during boot the firmware may report no functions (seen on
	 * the Aspire A315-58), although it reports them a few seconds later.
	 * Retry for a bounded time; the probe runs asynchronously, so this
	 * does not delay the boot.
	 */
	for (tries = 0; ; tries++) {
		err = acer_battery_get_status(bat, &status);
		if (!err && (status.uFunctionList & (HEALTH_MODE | CALIBRATION_MODE)))
			break;
		if (tries >= PROBE_RETRIES)
			break;
		mutex_unlock(&bat->lock);
		msleep(PROBE_RETRY_MS);
		mutex_lock(&bat->lock);
	}
	if (err)
		goto unlock;
	if (tries)
		dev_info(dev, "firmware ready after %u ms\n",
			 tries * PROBE_RETRY_MS);

	bat->function_list = status.uFunctionList &
			     (HEALTH_MODE | CALIBRATION_MODE);

	dev_info(dev, "health mode: %s, calibration mode: %s\n",
		 !(bat->function_list & HEALTH_MODE) ? "unavailable" :
		 status.uFunctionStatus[0] ? "on" : "off",
		 !(bat->function_list & CALIBRATION_MODE) ? "unavailable" :
		 status.uFunctionStatus[1] ? "active" : "inactive");

	if (!bat->function_list) {
		dev_info(dev, "firmware reports no supported battery functions\n");
		err = -ENODEV;
		goto unlock;
	}

	if (enable_health_mode >= 0) {
		err = acer_battery_set_mode(bat, HEALTH_MODE,
					    enable_health_mode > 0);
		if (err)
			dev_warn(dev, "enable_health_mode=%d not applied: %d\n",
				 enable_health_mode, err);
		/* Not fatal: the device stays usable through sysfs. */
		err = 0;
	}

unlock:
	mutex_unlock(&bat->lock);
	return err;
}

static const struct wmi_device_id acer_battery_id_table[] = {
	{ .guid_string = WMI_GUID },
	{ }
};
MODULE_DEVICE_TABLE(wmi, acer_battery_id_table);

static struct wmi_driver acer_battery_driver = {
	.driver = {
		.name = "acer-wmi-battery",
		.dev_groups = acer_battery_groups,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = acer_battery_id_table,
	.probe = acer_battery_probe,
};
module_wmi_driver(acer_battery_driver);

MODULE_DESCRIPTION("Acer battery health control driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Frederik Harwath <frederik@harwath.name>");
