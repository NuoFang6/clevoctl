// SPDX-License-Identifier: GPL-2.0
// CV15S BIOS 1.07.17THZX5 only. Never map EC RAM or expose arbitrary DSM calls.
#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/module.h>
#include <linux/swab.h>

static acpi_handle ec, dchu;
static struct kobject *node;
static DEFINE_MUTEX(lock);
static bool allow_modes, owned;
module_param(allow_modes, bool, 0400);
MODULE_PARM_DESC(allow_modes, "Allow experimental DCHU fan mode selection (default off)");

static int field(char *name, u16 *value)
{
	unsigned long long n;

	if (ACPI_FAILURE(acpi_evaluate_integer(ec, name, NULL, &n)) || n > U16_MAX)
		return -EIO;
	*value = n;
	return 0;
}

static bool ready(void)
{
	u16 ok;

	return !field("ECOK", &ok) && ok;
}

static bool slow_supported(void)
{
	unsigned long long bits;

	/* PK04 subcommand 8, byte 20 bit 0 = CCF1 bit 8. */
	return ACPI_SUCCESS(acpi_evaluate_integer(NULL, "\\CCF1", NULL, &bits)) &&
	       (bits & BIT(8));
}

/* FanSpeedSetting UpdateUI_{CPU,GPU}Fan: 2 * 60 / (period * 0.00005565217391304348). */
static unsigned int tach_rpm(u16 word)
{
	u16 ticks = swab16(word);

	return ticks ? DIV_ROUND_CLOSEST(2156250U, ticks) : 0;
}

static ssize_t rpm_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u16 cpu, gpu;

	guard(mutex)(&lock);
	if (!ready() || field("RPM1", &cpu) || field("RPM2", &gpu) ||
	    cpu == U16_MAX || gpu == U16_MAX)
		return -EIO;
	/* PK0C copies words; FanSpeedSetting reads [2]<<8 | [3], [4]<<8 | [5]. */
	return sysfs_emit(buf, "%u %u\n", tach_rpm(cpu), tach_rpm(gpu));
}

static int read_table(u16 *data)
{
	static char * const names[] = {
		"F1T1", "F1T2", "F1T3", "F1T4", "F1D1", "F1D2", "F1D3", "F1D4",
		"F2T1", "F2T2", "F2T3", "F2T4", "F2D1", "F2D2", "F2D3", "F2D4",
	};
	int i;

	if (!ready())
		return -EIO;
	for (i = 0; i < ARRAY_SIZE(names); i++)
		if (field(names[i], &data[i]))
			return -EIO;
	return 0;
}

static ssize_t table_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u16 data[16];
	int i, len = 0;

	guard(mutex)(&lock);
	if (read_table(data))
		return -EIO;
	for (i = 0; i < ARRAY_SIZE(data); i++)
		len += sysfs_emit_at(buf, len, "%u%c", data[i], i == 15 ? '\n' : ' ');
	return len;
}

static const guid_t guid = GUID_INIT(0x93f224e4, 0xfbdc, 0x4bbf,
			0xad, 0xd6, 0xdb, 0x71, 0xbd, 0xc0, 0xaf, 0xad);

/* PK0D returns the EC's D7 status in byte 14, not the mode selector. */
static ssize_t status_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u8 data[256] = {};
	union acpi_object arg = { .buffer = { .type = ACPI_TYPE_BUFFER,
		.length = sizeof(data), .pointer = data } };
	union acpi_object pkg = { .package = { .type = ACPI_TYPE_PACKAGE,
		.count = 1, .elements = &arg } };
	union acpi_object *reply;
	ssize_t ret = -EIO;

	guard(mutex)(&lock);
	if (!ready())
		return -ENODEV;
	reply = acpi_evaluate_dsm(dchu, &guid, 0, 0x0d, &pkg);
	if (reply && reply->type == ACPI_TYPE_BUFFER && reply->buffer.length >= 44)
		ret = sysfs_emit(buf, "%u %u %u\n", reply->buffer.pointer[14],
				 reply->buffer.pointer[12], reply->buffer.pointer[43]);
	ACPI_FREE(reply);
	return ret;
}

/* Fixed reads from PK0D and _Q5D. ECMD returns an all-zero buffer on timeout. */
static ssize_t read_mode(u8 command, char *buf)
{
	u8 data[8] = { 0x02, 0x80, command };
	union acpi_object arg = { .buffer = { .type = ACPI_TYPE_BUFFER,
		.length = sizeof(data), .pointer = data } };
	struct acpi_object_list args = { .count = 1, .pointer = &arg };
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *reply;
	ssize_t ret = -EIO;

	guard(mutex)(&lock);
	if (!ready())
		return -ENODEV;
	if (ACPI_FAILURE(acpi_evaluate_object(ec, "ECMD", &args, &out)))
		return -EIO;
	reply = out.pointer;
	if (reply && reply->type == ACPI_TYPE_BUFFER && reply->buffer.length == 6 &&
	    (command == 0xd7 || reply->buffer.pointer[2] <= 4)) {
		u8 value = reply->buffer.pointer[2];
		u16 cached;

		/* FCMD is not an echo. D7 is nonzero; D8 zero is entertainment
		 * only when confirmed by the BIOS ECPM translation in CPCM.
		 */
		if (value || (command == 0xd8 && !field("CPCM", &cached) && cached == 3))
			ret = sysfs_emit(buf, "%u\n", value);
	}
	ACPI_FREE(reply);
	return ret;
}

static ssize_t profile_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return read_mode(0xd8, buf);
}

static ssize_t fan_state_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return read_mode(0xd7, buf);
}

/* PK0E bytes 2..31. Preserve all three channels, including the unused one. */
static int read_payload(u8 *raw)
{
	int i, j;
	u16 v;
	char name[] = "F1T2";

	if (!ready())
		return -ENODEV;
	for (i = 0; i < 3; i++) {
		name[1] = '1' + i;
		for (j = 0; j < 4; j++) {
			name[2] = j % 2 ? 'D' : 'T';
			name[3] = '2' + j / 2;
			if (field(name, &v) || v > 255)
				return -EIO;
			raw[4 * i + j] = v;
		}
		name[2] = 'R';
		for (j = 0; j < 3; j++) {
			name[3] = '1' + j;
			if (field(name, &v))
				return -EIO;
			raw[12 + 6 * i + 2 * j] = v & 255;
			raw[13 + 6 * i + 2 * j] = v >> 8;
		}
	}
	return 0;
}

static ssize_t payload_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u8 data[30];

	guard(mutex)(&lock);
	if (read_payload(data))
		return -EIO;
	return sysfs_emit(buf, "%*phN\n", 30, data);
}

static ssize_t features_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u8 request[256] = { 8 };
	union acpi_object arg = { .buffer = { .type = ACPI_TYPE_BUFFER,
		.length = sizeof(request), .pointer = request } };
	union acpi_object pkg = { .package = { .type = ACPI_TYPE_PACKAGE,
		.count = 1, .elements = &arg } };
	union acpi_object *reply;
	ssize_t ret = -EIO;

	guard(mutex)(&lock);
	if (!ready())
		return -ENODEV;
	reply = acpi_evaluate_dsm(dchu, &guid, 0, 4, &pkg);
	if (reply && reply->type == ACPI_TYPE_BUFFER && reply->buffer.length >= 23 &&
	    reply->buffer.pointer[0] == 1)
		ret = sysfs_emit(buf, "%u %u %u\n", !!(reply->buffer.pointer[7] & BIT(7)),
				 !!(reply->buffer.pointer[13] & BIT(6)),
				 !!(reply->buffer.pointer[20] & BIT(0)));
	ACPI_FREE(reply);
	return ret;
}

static int option(u32 request)
{
	union acpi_object arg = { .integer = { .type = ACPI_TYPE_INTEGER,
		.value = request } };
	union acpi_object pkg = { .package = { .type = ACPI_TYPE_PACKAGE,
		.count = 1, .elements = &arg } };
	union acpi_object *reply;
	bool ok;

	if (!ready())
		return -ENODEV;
	reply = acpi_evaluate_dsm(dchu, &guid, 0, 0x79, &pkg);
	ok = reply && reply->type == ACPI_TYPE_INTEGER && reply->integer.value == 0x79;
	ACPI_FREE(reply);
	return ok ? 0 : -EIO;
}

static int select_mode(u8 mode)
{
	int ret;

	if (mode)
		owned = true; /* Even a failed reply may follow a completed command. */
	ret = option(0x01000000 | mode);
	if (!ret)
		owned = mode != 0;
	return ret;
}

/* KBLED SetSleepTimerTrigger: seconds in bits 8..23, 0xff enables D4. */
static ssize_t keyboard_timeout_store(struct kobject *k, struct kobj_attribute *a,
				      const char *buf, size_t len)
{
	u16 seconds;
	int ret;

	if (kstrtou16(buf, 10, &seconds) || (seconds && seconds < 5) || seconds > 3600)
		return -EINVAL;
	guard(mutex)(&lock);
	ret = option(0x18000000 | (seconds ? ((u32)seconds << 8) | 0xff : 0));
	return ret ? ret : (ssize_t)len;
}

static ssize_t modes_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%u %u\n", allow_modes, slow_supported());
}

static const u16 factory[] = { 40, 60, 80, 100, 63, 102, 204, 255,
			       40, 60, 80, 99, 63, 102, 204, 255 };
static u8 backup[30], applied[30];
static bool table_owned;

/* Send only the fixed PK0E structure. No user-supplied raw bytes or third fan. */
static int write_payload(const u8 *raw)
{
	u8 data[256] = {}, verify[30];
	union acpi_object arg = { .buffer = { .type = ACPI_TYPE_BUFFER,
		.length = sizeof(data), .pointer = data } };
	union acpi_object pkg = { .package = { .type = ACPI_TYPE_PACKAGE,
		.count = 1, .elements = &arg } };
	union acpi_object *reply;
	bool ok;

	if (!ready())
		return -ENODEV;
	memcpy(data + 2, raw, 30);
	reply = acpi_evaluate_dsm(dchu, &guid, 0, 0x0e, &pkg);
	ok = reply && reply->type == ACPI_TYPE_INTEGER && reply->integer.value == 0x14;
	ACPI_FREE(reply);
	if (!ok || read_payload(verify) || memcmp(raw, verify, 30))
		return -EIO;
	return 0;
}

static int restore_table(void)
{
	u8 now[30];

	if (!table_owned)
		return 0;
	if (read_payload(now))
		return -EIO;
	if (!memcmp(now, applied, 30)) {
		if (write_payload(backup))
			return -EIO;
	} else if (memcmp(now, backup, 30)) {
		return -ESTALE;
	}
	table_owned = false;
	return 0;
}

/* Positive rational, round ties to even like the OEM editor. */
static unsigned int nearest(unsigned int n, unsigned int d)
{
	unsigned int q = n / d, r = n % d;

	return q + (2 * r > d || (2 * r == d && (q & 1)));
}

static int encode_curve(int side, const unsigned int *v)
{
	unsigned int t[] = { 40, v[0], v[2], side ? 99 : 100 };
	unsigned int duty[] = { 25, v[1], v[3], 100 };
	int i;

	for (i = 0; i < 3; i++)
		if (t[i] >= t[i + 1] || duty[i] >= duty[i + 1])
			return -EINVAL;
	if (t[1] == 60 && duty[1] == 40 && t[2] == 80 && duty[2] == 80)
		return 0;
	for (i = 0; i < 2; i++) {
		applied[4 * side + 2 * i] = t[i + 1];
		applied[4 * side + 2 * i + 1] = nearest(255 * duty[i + 1], 100);
	}
	for (i = 0; i < 3; i++) {
		unsigned int r = nearest(204 * (duty[i + 1] - duty[i]), 5 * (t[i + 1] - t[i]));
		int pos = 12 + 6 * side + 2 * i;

		applied[pos] = r >> 8;
		applied[pos + 1] = r & 255;
	}
	return 0;
}

static int apply_table(const char *buf)
{
	unsigned int v[8] = { 60, 40, 80, 80, 60, 40, 80, 80 };
	u16 data[16];
	char extra;
	int ret;

	if (!sysfs_streq(buf, "table") &&
	    sscanf(buf, "table %3u %3u %3u %3u %3u %3u %3u %3u %c",
		   v, v+1, v+2, v+3, v+4, v+5, v+6, v+7, &extra) != 8)
		return -EINVAL;
	if (owned || table_owned || read_table(data) || memcmp(factory, data, sizeof(data)) ||
	    read_payload(backup))
		return -EBUSY;
	memcpy(applied, backup, 30);
	if (encode_curve(0, v) || encode_curve(1, v + 4))
		return -EINVAL;
	if (memcmp(backup, applied, 30)) {
		table_owned = true;
		if (write_payload(applied)) {
			if (!write_payload(backup))
				table_owned = false;
			return -EIO;
		}
	}
	ret = select_mode(6);
	if (ret) {
		select_mode(0);
		restore_table();
	}
	return ret;
}

static int release_mode(bool force)
{
	if ((owned || force) && select_mode(0))
		return -EIO;
	return restore_table();
}

static ssize_t mode_store(struct kobject *k, struct kobj_attribute *a,
			  const char *buf, size_t len)
{
	int ret;

	guard(mutex)(&lock);
	if (!allow_modes)
		return -EPERM;
	if (sysfs_streq(buf, "auto"))
		ret = release_mode(true);
	else if (sysfs_streq(buf, "release"))
		ret = release_mode(false);
	else if (owned || table_owned)
		return -EBUSY;
	else if (sysfs_streq(buf, "full"))
		ret = select_mode(1);
	else if (sysfs_streq(buf, "slow") && slow_supported())
		ret = select_mode(8);
	else if (!strncmp(buf, "table", 5))
		ret = apply_table(buf);
	else
		return -EINVAL;
	return ret ? ret : (ssize_t)len;
}

static struct kobj_attribute payload_attr = __ATTR_RO(payload);
static struct kobj_attribute features_attr = __ATTR_RO(features);
static struct kobj_attribute fan_state_attr = __ATTR_RO(fan_state);
static struct kobj_attribute profile_attr = __ATTR_RO(profile);
static struct kobj_attribute status_attr = __ATTR_RO(status);
static struct kobj_attribute rpm_attr = __ATTR_RO(rpm);
static struct kobj_attribute table_attr = __ATTR_RO(table);
static struct kobj_attribute modes_attr = __ATTR_RO(modes);
static struct kobj_attribute keyboard_timeout_attr = __ATTR_WO(keyboard_timeout);
static struct kobj_attribute mode_attr = __ATTR_WO(mode);
static struct attribute *attrs[] = { &rpm_attr.attr, &table_attr.attr,
	&modes_attr.attr, &status_attr.attr, &mode_attr.attr, &keyboard_timeout_attr.attr,
	&payload_attr.attr, &features_attr.attr, &profile_attr.attr, &fan_state_attr.attr, NULL };
static const struct attribute_group group = { .attrs = attrs };

static int __init cv15s_init(void)
{
	int ret;

	if (!dmi_match(DMI_SYS_VENDOR, "HASEE Computer") ||
	    !dmi_match(DMI_PRODUCT_NAME, "CV15S") || !dmi_match(DMI_BOARD_NAME, "CV15S") ||
	    !dmi_match(DMI_BIOS_VERSION, "1.07.17THZX5") ||
	    ACPI_FAILURE(acpi_get_handle(NULL, "\\_SB.PC00.LPCB.EC", &ec)) ||
	    ACPI_FAILURE(acpi_get_handle(NULL, "\\_SB.DCHU", &dchu)))
		return -ENODEV;
	node = kobject_create_and_add("cv15s_ec", kernel_kobj);
	if (!node)
		return -ENOMEM;
	ret = sysfs_create_group(node, &group);
	if (ret)
		kobject_put(node);
	return ret;
}

static void __exit cv15s_exit(void)
{
	sysfs_remove_group(node, &group);
	if (release_mode(false))
		pr_err("cv15s_ec: failed to restore automatic mode\n");
	kobject_put(node);
}
module_init(cv15s_init);
module_exit(cv15s_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CV15S tachometers, optional fan control and keyboard idle timeout");
