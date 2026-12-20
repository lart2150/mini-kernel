/*
 * mocainfo: print the MoCA board data the kernel registered (platform device bmoca.0) and the
 * GENET it is paired with. Read-only, touches no MoCA hardware (safe while the core is gated).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/bmoca.h>

static const char *bands[] = { "HIGHRF", "MIDRF", "WANRF", "EXT_D", "D_LOW", "D_HIGH", "E", "F", "G" };

static int __init mocainfo_init(void)
{
	struct device *dev = bus_find_device_by_name(&platform_bus_type, NULL, "bmoca.0");
	struct moca_platform_data *pd;
	struct resource *r;
	struct platform_device *pdev;
	int i;

	if (!dev) {
		printk(KERN_INFO "mocainfo: no bmoca.0 platform device\n");
		return -ENODEV;
	}
	pdev = to_platform_device(dev);
	pd = dev->platform_data;
	printk(KERN_INFO "mocainfo: driver=%s enet=%s id=%u mac=%08x:%08x\n",
	       dev->driver ? dev->driver->name : "(none)", pd->enet_name, pd->enet_id, pd->macaddr_hi, pd->macaddr_lo);
	printk(KERN_INFO "mocainfo: chip_id=%08x hw_rev=%08x (%s) rf_band=%u (%s) useDma=%d useSpi=%d 3450 i2c=%08llx/0x%02x\n",
	       pd->chip_id, pd->hw_rev, pd->hw_rev >= 0x2000 ? "MoCA 2.0" : "MoCA 1.1",
	       pd->rf_band, pd->rf_band < ARRAY_SIZE(bands) ? bands[pd->rf_band] : "?",
	       pd->useDma, pd->useSpi, (unsigned long long)pd->bcm3450_i2c_base, pd->bcm3450_i2c_addr);
	for (i = 0; i < pdev->num_resources; i++) {
		r = &pdev->resource[i];
		printk(KERN_INFO "mocainfo: resource %d %s %08llx-%08llx\n", i,
		       resource_type(r) == IORESOURCE_MEM ? "mem" : resource_type(r) == IORESOURCE_IRQ ? "irq" : "?",
		       (unsigned long long)r->start, (unsigned long long)r->end);
	}
	put_device(dev);
	return 0;
}
static void __exit mocainfo_exit(void) { }
module_init(mocainfo_init);
module_exit(mocainfo_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("Print TiVo Mini MoCA platform data");
