// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * colorful-n14-wmi - FlexiCharge (battery charge thresholds) for the
 * COLORFUL N14 notebook (BYD/BYDL WMI interface).
 *
 * Re-implements what iGameCenter (iGameAPI.N14 + Central.Wmi) does on
 * Windows: ACPIMethod.MemIO (WMI method id 2) on GUID
 * 3161C7C3-489F-4074-82AE-538101CCE1C2, implemented by \_SB.AMW0.WMBA.
 *
 * EC registers:
 *   0x5E  bit 7 = FlexiCharge enable, bits 0-6 = stop (end) percent
 *   0x5F  start percent
 *
 * The registers are reached either through the memory window 0xFE0B0400
 * (EC with Super I/O id 0x20/0x10, "XinHai" in Central.Wmi) or through the
 * index/data I/O pair 0x302/0x303, exactly like iGameCenter chooses.
 *
 * Exposed as the standard power_supply properties
 * charge_control_start_threshold / charge_control_end_threshold on BAT0,
 * which UPower and KDE Plasma understand.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/bits.h>
#include <linux/dmi.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/wmi.h>
#include <acpi/battery.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 14, 0)
#error "colorful-n14-wmi needs Linux 6.14 or newer (power_supply extensions)"
#endif

#define DRIVER_NAME		"colorful-n14-wmi"
#define N14_WMI_GUID		"3161C7C3-489F-4074-82AE-538101CCE1C2"

#define BYDL_SIGNATURE		0x4C445942	/* "BYDL" */
#define BYDL_ERROR		0x80000001
#define WMI_METHOD_MEMIO	2

#define BYDL_SPACE_MEMORY	0
#define BYDL_SPACE_IO		1

#define SIO_PORT		0x2E
#define SIO_CHIPID_HI		0x20
#define SIO_CHIPID_LO		0x21
#define XINHAI_ID_HI		0x20
#define XINHAI_ID_LO		0x10
#define XINHAI_EC_BASE		0xFE0B0400
#define LEGACY_EC_PORT		0x302

#define REG_FLEXI_MAX		0x5E
#define REG_FLEXI_MIN		0x5F
#define FLEXI_ENABLE		BIT(7)
#define FLEXI_PERCENT		GENMASK(6, 0)

struct bydl_packet {
	__le32 signature;
	__le64 address;
	u8 space;	/* 0 = memory, 1 = index/data I/O port pair */
	u8 write;	/* 0 = read, 1 = write */
	u8 width;	/* bits, memory space only */
	u8 index;	/* register index, I/O space only */
	__le64 value;
} __packed;
static_assert(sizeof(struct bydl_packet) == 24);

enum n14_ec_mode {
	N14_EC_XINHAI = 0,
	N14_EC_LEGACY = 1,
};

struct n14_wmi {
	struct wmi_device *wdev;
	struct mutex lock;	/* serialises read-modify-write of the EC */
	enum n14_ec_mode mode;
	struct acpi_battery_hook hook;
};

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Skip the COLORFUL N14 DMI check (use at your own risk)");

static int ec_mode = -1;
module_param(ec_mode, int, 0444);
MODULE_PARM_DESC(ec_mode, "EC access: -1 = auto (default), 0 = memory window, 1 = I/O 0x302");

static int bydl_memio(struct n14_wmi *n14, u8 space, bool write, u64 address,
		      u8 index, u8 value, u8 *out)
{
	struct bydl_packet pkt = {
		.signature = cpu_to_le32(BYDL_SIGNATURE),
		.address = cpu_to_le64(address),
		.space = space,
		.write = write,
		.width = 8,
		.index = index,
		.value = cpu_to_le64(value),
	};
	struct acpi_buffer in = { sizeof(pkt), &pkt };
	struct acpi_buffer result = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *obj;
	acpi_status status;
	int ret = 0;

	status = wmidev_evaluate_method(n14->wdev, 0, WMI_METHOD_MEMIO, &in, &result);
	if (ACPI_FAILURE(status))
		return -EIO;

	obj = result.pointer;
	if (!obj) {
		if (out)
			ret = -ENODATA;
		goto out;
	}
	if (obj->type != ACPI_TYPE_INTEGER || obj->integer.value == BYDL_ERROR) {
		ret = -EIO;
		goto out;
	}
	if (out)
		*out = obj->integer.value & 0xFF;
out:
	kfree(obj);
	return ret;
}

static int n14_ec_read(struct n14_wmi *n14, u8 reg, u8 *val)
{
	if (n14->mode == N14_EC_XINHAI)
		return bydl_memio(n14, BYDL_SPACE_MEMORY, false, XINHAI_EC_BASE + reg, 0, 0, val);
	return bydl_memio(n14, BYDL_SPACE_IO, false, LEGACY_EC_PORT, reg, 0, val);
}

static int n14_ec_write(struct n14_wmi *n14, u8 reg, u8 val)
{
	if (n14->mode == N14_EC_XINHAI)
		return bydl_memio(n14, BYDL_SPACE_MEMORY, true, XINHAI_EC_BASE + reg, 0, val, NULL);
	return bydl_memio(n14, BYDL_SPACE_IO, true, LEGACY_EC_PORT, reg, val, NULL);
}

/* Central.Wmi.Wmi.CheckEcBrand(0x20, 0x10) */
static int n14_detect_ec(struct n14_wmi *n14)
{
	u8 hi, lo;
	int ret;

	if (ec_mode == N14_EC_XINHAI || ec_mode == N14_EC_LEGACY) {
		n14->mode = ec_mode;
		return 0;
	}

	ret = bydl_memio(n14, BYDL_SPACE_IO, false, SIO_PORT, SIO_CHIPID_HI, 0, &hi);
	if (ret)
		return ret;
	ret = bydl_memio(n14, BYDL_SPACE_IO, false, SIO_PORT, SIO_CHIPID_LO, 0, &lo);
	if (ret)
		return ret;

	n14->mode = (hi == XINHAI_ID_HI && lo == XINHAI_ID_LO) ? N14_EC_XINHAI : N14_EC_LEGACY;
	dev_info(&n14->wdev->dev, "EC chip id %02x%02x, using %s access\n", hi, lo,
		 n14->mode == N14_EC_XINHAI ? "memory window" : "I/O port 0x302");
	return 0;
}

static int n14_get_thresholds(struct n14_wmi *n14, int *start, int *end)
{
	u8 max, min;
	int ret;

	ret = n14_ec_read(n14, REG_FLEXI_MAX, &max);
	if (ret)
		return ret;
	ret = n14_ec_read(n14, REG_FLEXI_MIN, &min);
	if (ret)
		return ret;

	*end = (max & FLEXI_ENABLE) ? (max & FLEXI_PERCENT) : 100;
	*start = min;
	return 0;
}

/* end == 100 behaves like iGameCenter's "charge to max" (ChargingOptimize(false)). */
static int n14_set_end(struct n14_wmi *n14, int end)
{
	u8 max, min;
	int ret;

	ret = n14_ec_read(n14, REG_FLEXI_MAX, &max);
	if (ret)
		return ret;

	if (end == 100)
		return n14_ec_write(n14, REG_FLEXI_MAX, max & ~FLEXI_ENABLE);

	/* Keep the hysteresis sane if userspace only sets the end threshold. */
	ret = n14_ec_read(n14, REG_FLEXI_MIN, &min);
	if (ret)
		return ret;
	if (min >= end) {
		ret = n14_ec_write(n14, REG_FLEXI_MIN, end > 10 ? end - 10 : 0);
		if (ret)
			return ret;
	}

	/* Central.Wmi.Wmi.SetBatteryMax(): 0x80 + max */
	return n14_ec_write(n14, REG_FLEXI_MAX, FLEXI_ENABLE | end);
}

static int n14_psy_get(struct power_supply *psy, const struct power_supply_ext *ext,
		       void *data, enum power_supply_property psp,
		       union power_supply_propval *val)
{
	struct n14_wmi *n14 = data;
	int start, end, ret;

	mutex_lock(&n14->lock);
	ret = n14_get_thresholds(n14, &start, &end);
	mutex_unlock(&n14->lock);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		val->intval = start;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		val->intval = end;
		return 0;
	default:
		return -EINVAL;
	}
}

static int n14_psy_set(struct power_supply *psy, const struct power_supply_ext *ext,
		       void *data, enum power_supply_property psp,
		       const union power_supply_propval *val)
{
	struct n14_wmi *n14 = data;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		if (val->intval < 0 || val->intval > 99)
			return -EINVAL;
		mutex_lock(&n14->lock);
		ret = n14_ec_write(n14, REG_FLEXI_MIN, val->intval);
		mutex_unlock(&n14->lock);
		return ret;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		if (val->intval < 1 || val->intval > 100)
			return -EINVAL;
		mutex_lock(&n14->lock);
		ret = n14_set_end(n14, val->intval);
		mutex_unlock(&n14->lock);
		return ret;
	default:
		return -EINVAL;
	}
}

static int n14_psy_writeable(struct power_supply *psy, const struct power_supply_ext *ext,
			     void *data, enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD ||
	       psp == POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD;
}

static const enum power_supply_property n14_psy_props[] = {
	POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
};

static const struct power_supply_ext n14_psy_ext = {
	.name			= DRIVER_NAME,
	.properties		= n14_psy_props,
	.num_properties		= ARRAY_SIZE(n14_psy_props),
	.get_property		= n14_psy_get,
	.set_property		= n14_psy_set,
	.property_is_writeable	= n14_psy_writeable,
};

static int n14_battery_add(struct power_supply *battery, struct acpi_battery_hook *hook)
{
	struct n14_wmi *n14 = container_of(hook, struct n14_wmi, hook);

	return power_supply_register_extension(battery, &n14_psy_ext, &n14->wdev->dev, n14);
}

static int n14_battery_remove(struct power_supply *battery, struct acpi_battery_hook *hook)
{
	power_supply_unregister_extension(battery, &n14_psy_ext);
	return 0;
}

static const struct dmi_system_id n14_dmi_table[] = {
	{
		.ident = "COLORFUL N14",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "COLORFUL"),
			DMI_MATCH(DMI_PRODUCT_NAME, "N14"),
		},
	},
	{ }
};

static int n14_wmi_probe(struct wmi_device *wdev, const void *context)
{
	struct n14_wmi *n14;
	int start, end, ret;

	if (!dmi_check_system(n14_dmi_table)) {
		if (!force)
			return -ENODEV;
		dev_warn(&wdev->dev, "unsupported machine, loading because force=1\n");
	}

	n14 = devm_kzalloc(&wdev->dev, sizeof(*n14), GFP_KERNEL);
	if (!n14)
		return -ENOMEM;

	n14->wdev = wdev;
	ret = devm_mutex_init(&wdev->dev, &n14->lock);
	if (ret)
		return ret;

	ret = n14_detect_ec(n14);
	if (ret)
		return dev_err_probe(&wdev->dev, ret, "EC detection failed\n");

	ret = n14_get_thresholds(n14, &start, &end);
	if (ret)
		return dev_err_probe(&wdev->dev, ret, "cannot read FlexiCharge state\n");
	dev_info(&wdev->dev, "FlexiCharge %s, start %d%%, end %d%%\n",
		 end < 100 ? "on" : "off", start, end);

	n14->hook.name = "COLORFUL N14 FlexiCharge";
	n14->hook.add_battery = n14_battery_add;
	n14->hook.remove_battery = n14_battery_remove;

	return devm_battery_hook_register(&wdev->dev, &n14->hook);
}

static const struct wmi_device_id n14_wmi_id_table[] = {
	{ N14_WMI_GUID, NULL },
	{ }
};
MODULE_DEVICE_TABLE(wmi, n14_wmi_id_table);

static struct wmi_driver n14_wmi_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = n14_wmi_id_table,
	.probe = n14_wmi_probe,
	.no_singleton = true,
};
module_wmi_driver(n14_wmi_driver);

MODULE_DESCRIPTION("COLORFUL N14 FlexiCharge battery charge thresholds via BYDL WMI");
MODULE_LICENSE("GPL");
