/*
 * ledblink: blink the TiVo Mini's front-panel LED via TiVo's own gpio.ko (exported gpioSet).
 * frontpanel.ko drives TiVo GPIO 6 (= aon_gpio_06, SoC pin 102) with gpioSet(6, v); it reads 1 (on)
 * at idle. On load: `count` on/off cycles of `ms` each, then gpioSet(line, restore). Needs gpio.ko.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/delay.h>

extern int gpioSet(int line, int value);

static int line = 6;
module_param(line, int, 0444);
static int count = 10;
module_param(count, int, 0444);
static int ms = 500;
module_param(ms, int, 0444);
static int restore = 1;
module_param(restore, int, 0444);

static int __init ledblink_init(void)
{
	int i;
	printk(KERN_INFO "ledblink: TiVo gpio %d, %d cycles of %d ms\n", line, count, ms);
	for (i = 0; i < count; i++) {
		gpioSet(line, 0);
		msleep(ms);
		gpioSet(line, 1);
		msleep(ms);
	}
	gpioSet(line, restore);
	printk(KERN_INFO "ledblink: done, gpio %d = %d\n", line, restore);
	return 0;
}
static void __exit ledblink_exit(void) { }
module_init(ledblink_init);
module_exit(ledblink_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("mini-re");
MODULE_DESCRIPTION("Blink the TiVo Mini front LED via gpio.ko");
