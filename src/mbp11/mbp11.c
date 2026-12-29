// SPDX-License-Identifier: GPL-2.0
/*
 * mbp11 - power down MacBookPro11,1 hardware that this setup never uses and
 * keep the slow parts of the firmware out of suspend and resume.
 *
 * Camera: _PTS polls up to 5000 times for the camera to reach D3 and _WAK
 * powers it up again. CMPE(0) is Apple's own method for cutting its power.
 * Audio: without a driver both HDA controllers stay in D0; D3 runs _PS3,
 * which switches off the codec's supply.
 * CPUs: the second core takes seconds to come up inside the resume path but
 * only milliseconds in the running system.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/cpu.h>
#include <linux/dmi.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

static struct cpumask parked;

static const struct pci_device_id audio_ids[] = {
	{ PCI_DEVICE(0x8086, 0x9c20) },	/* analog codec, microphone */
	{ PCI_DEVICE(0x8086, 0x0a0c) },	/* HDMI/DP audio */
	{ }
};

static void audio_off(void)
{
	const struct pci_device_id *id;
	struct pci_dev *dev;

	for (id = audio_ids; id->vendor; id++) {
		dev = pci_get_device(id->vendor, id->device, NULL);
		if (!dev)
			continue;
		device_lock(&dev->dev);
		if (!dev->dev.driver && pci_set_power_state(dev, PCI_D3hot))
			pci_warn(dev, "D3 failed\n");
		device_unlock(&dev->dev);
		pci_dev_put(dev);
	}
}

static void camera_off(void)
{
	struct pci_dev *dev = pci_get_device(0x14e4, 0x1570, NULL);
	acpi_status status;

	/* The kernel must not touch config space that is about to disappear. */
	if (dev) {
		pci_stop_and_remove_bus_device_locked(dev);
		pci_dev_put(dev);
	}
	status = acpi_execute_simple_method(NULL, "\\_SB.PCI0.RP02.CMRA.CMPE", 0);
	if (ACPI_FAILURE(status))
		pr_warn("camera: %s\n", acpi_format_exception(status));
}

static void unpark_cpus(void)
{
	unsigned int cpu;

	for_each_cpu(cpu, &parked)
		if (add_cpu(cpu))
			pr_warn("CPU%u stays offline\n", cpu);
	cpumask_clear(&parked);
}

static void wake_fn(struct work_struct *work)
{
	unpark_cpus();
	camera_off();
	audio_off();
}
static DECLARE_WORK(wake_work, wake_fn);

static int prepare_notify(struct notifier_block *nb, unsigned long event, void *p)
{
	unsigned int cpu;

	if (event != PM_SUSPEND_PREPARE)
		return NOTIFY_DONE;
	flush_work(&wake_work);
	for (cpu = nr_cpu_ids - 1; cpu > 0; cpu--)
		if (cpu_online(cpu) && !remove_cpu(cpu))
			cpumask_set_cpu(cpu, &parked);
	return NOTIFY_OK;
}

static int post_notify(struct notifier_block *nb, unsigned long event, void *p)
{
	if (event == PM_POST_SUSPEND)
		schedule_work(&wake_work);
	return NOTIFY_DONE;
}

/* CPU hotplug is off between the kernel's own notifiers (priority 0). */
static struct notifier_block prepare_nb = { .notifier_call = prepare_notify, .priority = 1 };
static struct notifier_block post_nb = { .notifier_call = post_notify, .priority = -1 };

static const struct dmi_system_id machine[] = {
	{ .matches = { DMI_MATCH(DMI_SYS_VENDOR, "Apple Inc."),
		       DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "MacBookPro11,1") } },
	{ }
};
MODULE_DEVICE_TABLE(dmi, machine);

static int __init mbp11_init(void)
{
	int err;

	if (!dmi_check_system(machine))
		return -ENODEV;
	err = register_pm_notifier(&prepare_nb);
	if (err)
		return err;
	err = register_pm_notifier(&post_nb);
	if (err) {
		unregister_pm_notifier(&prepare_nb);
		return err;
	}
	schedule_work(&wake_work);
	return 0;
}

static void __exit mbp11_exit(void)
{
	unregister_pm_notifier(&prepare_nb);
	unregister_pm_notifier(&post_nb);
	flush_work(&wake_work);
}

module_init(mbp11_init);
module_exit(mbp11_exit);
MODULE_DESCRIPTION("MacBookPro11,1: unused hardware off, fast suspend");
MODULE_LICENSE("GPL");
