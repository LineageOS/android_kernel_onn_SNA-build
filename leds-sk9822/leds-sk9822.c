// SPDX-License-Identifier: GPL-2.0
/*
 * SK9822 LED chain driver for the onn. Streaming Device 4K pro (jarvis)
 *
 * The SK9822 is an APA102-compatible LED driver with a two-wire (data and
 * clock) interface. The LEDs are bit-banged on the GPIOs named in the
 * "sdmc, sk9822" device tree node. The sysfs interface matches the vendor
 * driver, which the stock lights HAL uses:
 *
 *   /sys/class/sk9822_led/led_num   number of LEDs in the chain (read-only)
 *   /sys/class/sk9822_led/led_ctrl  "<led> 0x<frame>" sets one LED (write-only)
 *   /sys/class/sk9822_led/led_boot  flag kept for userspace (read-write)
 *
 * <led> counts from 1. <frame> is the LED's 32-bit frame in wire order:
 * 0xe0 ORed with a 5-bit global brightness, then blue, green and red.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>

#define SK9822_MAX_LEDS		9
#define SK9822_FRAME_MARKER	0xe0000000

struct sk9822 {
	struct gpio_desc *data;
	struct gpio_desc *clock;
	u32 num_leds;
	u32 frames[SK9822_MAX_LEDS];
	u8 boot;
	/* Protects frames, boot and the bus. */
	struct mutex lock;
};

/* Class attributes carry no device context, so only one chain is supported. */
static struct sk9822 *sk9822_chain;

static void sk9822_write_byte(struct sk9822 *chip, u8 byte)
{
	int bit;

	/* MSB first; the LED samples data on the rising clock edge. */
	for (bit = 7; bit >= 0; bit--) {
		gpiod_set_raw_value(chip->data, (byte >> bit) & 1);
		udelay(1);
		gpiod_set_raw_value(chip->clock, 1);
		udelay(1);
		gpiod_set_raw_value(chip->clock, 0);
	}
}

static void sk9822_write_frame(struct sk9822 *chip, u32 frame)
{
	sk9822_write_byte(chip, frame >> 24);
	sk9822_write_byte(chip, frame >> 16);
	sk9822_write_byte(chip, frame >> 8);
	sk9822_write_byte(chip, frame);
}

static void sk9822_update(struct sk9822 *chip)
{
	u32 i;

	sk9822_write_frame(chip, 0x00000000);	/* start frame */
	for (i = 0; i < chip->num_leds; i++)
		sk9822_write_frame(chip, chip->frames[i]);
	sk9822_write_frame(chip, 0xffffffff);	/* end frame */
}

static ssize_t led_ctrl_store(struct class *class, struct class_attribute *attr,
			      const char *buf, size_t count)
{
	struct sk9822 *chip = sk9822_chain;
	unsigned int led, frame;

	if (sscanf(buf, "%u %x", &led, &frame) != 2)
		return -EINVAL;
	if (led < 1 || led > chip->num_leds)
		return -EINVAL;
	if ((frame & SK9822_FRAME_MARKER) != SK9822_FRAME_MARKER)
		return -EINVAL;

	mutex_lock(&chip->lock);
	chip->frames[led - 1] = frame;
	sk9822_update(chip);
	mutex_unlock(&chip->lock);

	return count;
}
static CLASS_ATTR_WO(led_ctrl);

static ssize_t led_num_show(struct class *class, struct class_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%u\n", sk9822_chain->num_leds);
}
static CLASS_ATTR_RO(led_num);

static ssize_t led_boot_show(struct class *class, struct class_attribute *attr,
			     char *buf)
{
	struct sk9822 *chip = sk9822_chain;
	u8 boot;

	mutex_lock(&chip->lock);
	boot = chip->boot;
	mutex_unlock(&chip->lock);

	return sysfs_emit(buf, "%u\n", boot);
}

static ssize_t led_boot_store(struct class *class, struct class_attribute *attr,
			      const char *buf, size_t count)
{
	struct sk9822 *chip = sk9822_chain;
	u8 boot;
	int ret;

	ret = kstrtou8(buf, 10, &boot);
	if (ret)
		return ret;

	mutex_lock(&chip->lock);
	chip->boot = boot;
	mutex_unlock(&chip->lock);

	return count;
}
static CLASS_ATTR_RW(led_boot);

static struct attribute *sk9822_class_attrs[] = {
	&class_attr_led_ctrl.attr,
	&class_attr_led_num.attr,
	&class_attr_led_boot.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sk9822_class);

static struct class sk9822_class = {
	.name = "sk9822_led",
	.owner = THIS_MODULE,
	.class_groups = sk9822_class_groups,
};

static struct gpio_desc *sk9822_get_gpio(struct device *dev, const char *name)
{
	int gpio, ret;

	/*
	 * The vendor binding uses plain "dat_pin"/"clk_pin" properties, which
	 * gpiod_get() cannot look up. Their flags are ignored: the vendor
	 * driver drives raw levels, so this one does too.
	 */
	gpio = of_get_named_gpio(dev->of_node, name, 0);
	if (gpio < 0)
		return ERR_PTR(dev_err_probe(dev, gpio, "invalid %s\n", name));

	/* Both lines idle high, as the vendor driver leaves them. */
	ret = devm_gpio_request_one(dev, gpio, GPIOF_OUT_INIT_HIGH, name);
	if (ret)
		return ERR_PTR(dev_err_probe(dev, ret, "failed to request %s\n",
					     name));

	return gpio_to_desc(gpio);
}

static int sk9822_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sk9822 *chip;
	u32 i;
	int ret;

	if (sk9822_chain)
		return -EBUSY;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	ret = of_property_read_u32(dev->of_node, "led_num", &chip->num_leds);
	if (ret)
		return dev_err_probe(dev, ret, "missing led_num\n");
	if (!chip->num_leds || chip->num_leds > SK9822_MAX_LEDS)
		return dev_err_probe(dev, -EINVAL, "unsupported led_num %u\n",
				     chip->num_leds);

	chip->data = sk9822_get_gpio(dev, "dat_pin");
	if (IS_ERR(chip->data))
		return PTR_ERR(chip->data);

	chip->clock = sk9822_get_gpio(dev, "clk_pin");
	if (IS_ERR(chip->clock))
		return PTR_ERR(chip->clock);

	/*
	 * Start with every LED off at zero brightness. Like the vendor driver,
	 * send nothing until userspace sets an LED, so whatever the bootloader
	 * showed stays lit until then.
	 */
	for (i = 0; i < chip->num_leds; i++)
		chip->frames[i] = SK9822_FRAME_MARKER;

	mutex_init(&chip->lock);
	sk9822_chain = chip;

	ret = class_register(&sk9822_class);
	if (ret) {
		sk9822_chain = NULL;
		return dev_err_probe(dev, ret, "failed to register class\n");
	}

	dev_info(dev, "%u LEDs\n", chip->num_leds);

	return 0;
}

static int sk9822_remove(struct platform_device *pdev)
{
	class_unregister(&sk9822_class);
	sk9822_chain = NULL;

	return 0;
}

static const struct of_device_id sk9822_of_match[] = {
	{ .compatible = "sdmc, sk9822" },
	{ }
};
MODULE_DEVICE_TABLE(of, sk9822_of_match);

static struct platform_driver sk9822_driver = {
	.probe = sk9822_probe,
	.remove = sk9822_remove,
	.driver = {
		.name = "leds-sk9822",
		.of_match_table = sk9822_of_match,
	},
};
module_platform_driver(sk9822_driver);

MODULE_DESCRIPTION("SK9822 LED chain driver");
MODULE_LICENSE("GPL");
