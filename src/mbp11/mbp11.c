// SPDX-License-Identifier: GPL-2.0
/*
 * mbp11 - power down MacBookPro11,1 hardware that this setup never uses and
 * keep the slow parts of the firmware out of suspend and resume.
 *
 * Camera: _PTS polls up to 5000 times for the camera to reach D3 and _WAK
 * powers it up again. CMPE(0) is Apple's own method for switching it off.
 * Card reader: SRST(1) and SPWR(0), its reset and supply, are Apple's own too.
 * Before a restart it gets power again, or the firmware takes 4 s longer.
 * Audio: without a driver both HDA controllers and the codec stay in D0.
 * WLAN: only macOS has the SMC cut the card's supply in S3. Here a device
 * between card and root port in the suspend order does it.
 * Panel: the first frame keeps the firmware's mode instead of a black screen.
 * CPUs: the second core takes seconds to come up inside the resume path but
 * only milliseconds in the running system.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <drm/drm_connector.h>
#include <drm/drm_device.h>
#include <drm/drm_modeset_lock.h>
#include <sound/hda_register.h>
#include <sound/hda_verbs.h>

static struct cpumask parked;

static const struct pci_device_id audio_ids[] = {
	{ PCI_DEVICE(0x8086, 0x9c20) },	/* analog codec, microphone */
	{ PCI_DEVICE(0x8086, 0x0a0c) },	/* HDMI/DP audio */
	{ }
};

#define CODEC(verb, arg)	(1 << 20 | (verb) << 8 | (arg))	/* node 1: the whole codec */

static u32 codec_verb(void __iomem *hda, u32 verb)
{
	u16 irs;

	writew(AZX_IRS_VALID, hda + AZX_REG_IRS);
	writel(verb, hda + AZX_REG_IC);
	writew(AZX_IRS_BUSY, hda + AZX_REG_IRS);
	if (readw_poll_timeout(hda + AZX_REG_IRS, irs,
			       (irs & (AZX_IRS_VALID | AZX_IRS_BUSY)) == AZX_IRS_VALID, 10, 1000))
		return 0;
	return readl(hda + AZX_REG_IR);
}

/* Headphone jack, speakers and microphone: codec to D3, then no clock on its link. */
static void codec_off(struct pci_dev *dev)
{
	void __iomem *hda;
	u32 state = 0;
	u8 gctl;

	if (pci_enable_device_mem(dev))
		return;
	hda = pci_ioremap_bar(dev, 0);
	if (hda) {
		writeb(0, hda + AZX_REG_GCTL);
		readb_poll_timeout(hda + AZX_REG_GCTL, gctl, !(gctl & AZX_GCTL_RESET), 10, 1000);
		usleep_range(100, 200);
		writeb(AZX_GCTL_RESET, hda + AZX_REG_GCTL);
		readb_poll_timeout(hda + AZX_REG_GCTL, gctl, gctl & AZX_GCTL_RESET, 10, 1000);
		usleep_range(1000, 1200);
		codec_verb(hda, CODEC(AC_VERB_SET_POWER_STATE, AC_PWRST_D3));
		if (read_poll_timeout(codec_verb, state,
				      (state & (AC_PWRST_ACTUAL | AC_PWRST_CLK_STOP_OK)) ==
				      (AC_PWRST_D3 << AC_PWRST_ACTUAL_SHIFT | AC_PWRST_CLK_STOP_OK),
				      1000, 500000, false, hda, CODEC(AC_VERB_GET_POWER_STATE, 0)))
			pci_warn(dev, "codec stays on: %#x\n", state);
		writeb(0, hda + AZX_REG_GCTL);
		readb_poll_timeout(hda + AZX_REG_GCTL, gctl, !(gctl & AZX_GCTL_RESET), 10, 1000);
		iounmap(hda);
	}
	pci_disable_device(dev);
}

static void audio_off(void)
{
	const struct pci_device_id *id;
	struct pci_dev *dev;

	for (id = audio_ids; id->vendor; id++) {
		dev = pci_get_device(id->vendor, id->device, NULL);
		if (!dev)
			continue;
		device_lock(&dev->dev);
		if (!dev->dev.driver) {
			if (id == audio_ids)
				codec_off(dev);
			if (pci_set_power_state(dev, PCI_D3hot))
				pci_warn(dev, "D3 failed\n");
		}
		device_unlock(&dev->dev);
		pci_dev_put(dev);
	}
}

static void acpi_switch(char *method, u64 arg)
{
	acpi_status status = acpi_execute_simple_method(NULL, method, arg);

	if (ACPI_FAILURE(status))
		pr_warn("%s: %s\n", method, acpi_format_exception(status));
}

static void card_reader_off(void)
{
	acpi_switch("\\_SB.PCI0.XHC1.SRST", 1);
	acpi_switch("\\_SB.PCI0.XHC1.SPWR", 0);
}

/*
 * With power but no USB link the reader stops answering after about 0.6 s. That is
 * how the firmware finds it: it waits 3 s for an answer, then resets it. A reader
 * that has been on for 0.3 s at the restart answers at once. Measured: 0 s and
 * 0.7 s are too short and too long. Its USB port has to stay off (udev rule).
 */
static int restart_notify(struct notifier_block *nb, unsigned long event, void *p)
{
	if (event == SYS_RESTART) {
		acpi_switch("\\_SB.PCI0.XHC1.SPWR", 1);
		acpi_switch("\\_SB.PCI0.XHC1.SRST", 0);
		msleep(300);
	}
	return NOTIFY_DONE;
}
static struct notifier_block restart_nb = { .notifier_call = restart_notify };

static void camera_off(void)
{
	struct pci_dev *dev = pci_get_device(0x14e4, 0x1570, NULL);

	/* The kernel must not touch config space that is about to disappear. */
	if (dev) {
		pci_stop_and_remove_bus_device_locked(dev);
		pci_dev_put(dev);
	}
	acpi_switch("\\_SB.PCI0.RP02.CMRA.CMPE", 0);
}

/*
 * The panel has 8 bits per colour, but the "max bpc" property starts at 12.
 * wlroots sets it to 8, and changing it takes a full modeset: 1.3 s. So start
 * with 8. Needs i915 to be loaded first.
 */
static void panel_bpc(void)
{
	struct pci_dev *gpu = pci_get_domain_bus_and_slot(0, 0, PCI_DEVFN(2, 0));
	struct drm_connector_list_iter iter;
	struct drm_connector *connector;
	struct drm_device *drm;

	if (!gpu)
		return;
	device_lock(&gpu->dev);
	drm = pci_get_drvdata(gpu);
	if (drm && gpu->dev.driver && !strcmp(gpu->dev.driver->name, "i915")) {
		drm_modeset_lock(&drm->mode_config.connection_mutex, NULL);
		drm_connector_list_iter_begin(drm, &iter);
		drm_for_each_connector_iter(connector, &iter)
			if (connector->connector_type == DRM_MODE_CONNECTOR_eDP)
				connector->state->max_requested_bpc = 8;
		drm_connector_list_iter_end(&iter);
		drm_modeset_unlock(&drm->mode_config.connection_mutex);
	}
	device_unlock(&gpu->dev);
	pci_dev_put(gpu);
}

#define EC_POWER	0x03
#define EC_POWER_WLAN	BIT(3)	/* APWC in the DSDT */

static struct pci_dev *wlan_card, *wlan_port;
static struct platform_device *wlan_switch;

static int wlan_power(bool on)
{
	u8 reg;
	int err = ec_read(EC_POWER, &reg);

	return err ?: ec_write(EC_POWER, on ? reg | EC_POWER_WLAN : reg & ~EC_POWER_WLAN);
}

static int wlan_suspend(struct device *dev)
{
	pcie_capability_set_word(wlan_port, PCI_EXP_LNKCTL, PCI_EXP_LNKCTL_LD);
	wlan_power(false);
	return 0;
}

/* The SMC switches the card on by itself at wake-up, but not after an aborted suspend. */
static int wlan_resume(struct device *dev)
{
	int try, ms;
	u32 id;

	for (try = 0; try < 3; try++) {
		if (try) {		/* off and on again, like Apple's APPU */
			wlan_suspend(dev);
			msleep(263);
		}
		wlan_power(true);
		pcie_capability_clear_word(wlan_port, PCI_EXP_LNKCTL, PCI_EXP_LNKCTL_LD);
		for (ms = 0; ms < 1000; ms += 5) {
			if (!pci_bus_read_config_dword(wlan_card->bus, wlan_card->devfn, 0, &id) &&
			    id == (wlan_card->vendor | wlan_card->device << 16))
				return 0;
			msleep(5);
		}
	}
	pci_warn(wlan_card, "no answer after power-on\n");
	return 0;
}

static const struct dev_pm_ops wlan_pm = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(wlan_suspend, wlan_resume)
};
static struct platform_driver wlan_driver = {
	.driver = { .name = "mbp11-wlan", .pm = &wlan_pm },
};

static void wlan_switch_remove(void)
{
	if (wlan_switch) {
		platform_device_unregister(wlan_switch);
		platform_driver_unregister(&wlan_driver);
	}
	pci_dev_put(wlan_port);
	pci_dev_put(wlan_card);
}

static void wlan_switch_add(void)
{
	struct platform_device *pdev;

	wlan_card = pci_get_device(0x14e4, 0x43a0, NULL);
	if (!wlan_card)
		return;
	wlan_port = pci_dev_get(pci_upstream_bridge(wlan_card));
	pdev = platform_device_register_simple("mbp11-wlan", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev))
		return;
	/* The driver only comes with both links: without them the order is wrong. */
	if (!device_link_add(&pdev->dev, &wlan_port->dev, DL_FLAG_STATELESS) ||
	    !device_link_add(&wlan_card->dev, &pdev->dev, DL_FLAG_STATELESS) ||
	    platform_driver_register(&wlan_driver)) {
		pr_warn("WLAN: supply stays on in S3\n");
		platform_device_unregister(pdev);
		return;
	}
	wlan_switch = pdev;
}

static void unpark_cpus(void)
{
	unsigned int cpu;

	/* add_cpu() itself waits until the kernel's notifier has allowed hotplug again. */
	for_each_cpu(cpu, &parked)
		if (add_cpu(cpu) < 0)
			pr_warn("CPU%u stays offline\n", cpu);
		else
			cpumask_clear_cpu(cpu, &parked);
}

static void wake_fn(struct work_struct *work)
{
	unpark_cpus();
	card_reader_off();
	camera_off();
	audio_off();
}
static DECLARE_WORK(wake_work, wake_fn);

static int pm_notify(struct notifier_block *nb, unsigned long event, void *p)
{
	unsigned int cpu;

	/* Also comes when a later notifier refuses the suspend. */
	if (event == PM_POST_SUSPEND)
		schedule_work(&wake_work);
	if (event != PM_SUSPEND_PREPARE)
		return NOTIFY_DONE;
	flush_work(&wake_work);
	for (cpu = nr_cpu_ids - 1; cpu > 0; cpu--)
		if (cpu_online(cpu) && !remove_cpu(cpu))
			cpumask_set_cpu(cpu, &parked);
	return NOTIFY_OK;
}

/* Before the kernel's own notifier (priority 0), which switches CPU hotplug off. */
static struct notifier_block pm_nb = { .notifier_call = pm_notify, .priority = 1 };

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
	err = register_pm_notifier(&pm_nb);
	if (err)
		return err;
	register_reboot_notifier(&restart_nb);
	panel_bpc();
	wlan_switch_add();
	schedule_work(&wake_work);
	return 0;
}

static void __exit mbp11_exit(void)
{
	wlan_switch_remove();
	unregister_reboot_notifier(&restart_nb);
	unregister_pm_notifier(&pm_nb);
	flush_work(&wake_work);
}

module_init(mbp11_init);
module_exit(mbp11_exit);
MODULE_DESCRIPTION("MacBookPro11,1: unused hardware off, fast suspend");
MODULE_SOFTDEP("pre: i915");	/* panel_bpc() */
MODULE_LICENSE("GPL");
