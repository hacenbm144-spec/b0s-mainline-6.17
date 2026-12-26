// SPDX-License-Identifier: GPL-2.0
/*
 * kxbtlpm: Bluetooth chip may doze. Samsung's bcm43xx.c raises BT_WAKE (gpc8-1) when the UART starts to send and drops it
 * one second after the last start; kxbt held it high all the time. Wraps start_tx of the Bluetooth UART (kxbt must be loaded).
 * Hardware flow control (CTS) holds our bytes until the chip is awake; the UART itself stays on, so the chip can send any time.
 * rmmod puts the old ops back and leaves BT_WAKE high.   cat parameters/ups, downs = how often
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/serial_core.h>
#include <linux/timer.h>
#include <linux/delay.h>

#define GPC8_PA 0x11c30180
static uint idle_ms = 1000, ups, downs;
module_param(idle_ms, uint, 0644);
module_param(ups, uint, 0444);
module_param(downs, uint, 0444);

static struct device *dev;
static struct uart_port *port;
static const struct uart_ops *old_ops;
static struct uart_ops new_ops;
static void __iomem *gpc8;
static DEFINE_SPINLOCK(lk);
static bool high = true;

static void wake(bool on)	/* lk held */
{
	u32 v = readl(gpc8 + 4);

	writel(on ? v | BIT(1) : v & ~BIT(1), gpc8 + 4);
	high = on;
	if (on)
		ups++;
	else
		downs++;
}

static void lpm_idle(struct timer_list *t);
static DEFINE_TIMER(idle, lpm_idle);
static void lpm_idle(struct timer_list *t)
{
	unsigned long f;

	uart_port_lock_irqsave(port, &f);
	if (port->state && !kfifo_is_empty(&port->state->port.xmit_fifo)) {
		mod_timer(&idle, jiffies + msecs_to_jiffies(idle_ms));	/* still sending */
	} else {
		spin_lock(&lk);
		if (high)
			wake(false);
		spin_unlock(&lk);
	}
	uart_port_unlock_irqrestore(port, f);
}

static void lpm_start_tx(struct uart_port *p)	/* port lock held */
{
	spin_lock(&lk);
	if (!high)
		wake(true);
	spin_unlock(&lk);
	mod_timer(&idle, jiffies + msecs_to_jiffies(idle_ms));
	old_ops->start_tx(p);
}

static int __init kxbtlpm_init(void)
{
	unsigned long f;

	dev = bus_find_device_by_name(&platform_bus_type, NULL, "10840000.serial");
	port = dev ? dev_get_drvdata(dev) : NULL;
	gpc8 = ioremap(GPC8_PA, 0x10);
	if (!port || port->mapbase != 0x10840000 || !port->ops || !port->ops->start_tx || !gpc8) {
		if (gpc8)
			iounmap(gpc8);
		put_device(dev);
		return -ENODEV;
	}
	high = !!(readl(gpc8 + 4) & BIT(1));
	uart_port_lock_irqsave(port, &f);
	old_ops = port->ops;
	new_ops = *old_ops;
	new_ops.start_tx = lpm_start_tx;
	smp_wmb();
	WRITE_ONCE(port->ops, &new_ops);
	uart_port_unlock_irqrestore(port, f);
	mod_timer(&idle, jiffies + msecs_to_jiffies(idle_ms));
	pr_info("kxbtlpm: on, BT_WAKE was %d\n", high);
	return 0;
}

static void __exit kxbtlpm_exit(void)
{
	unsigned long f;

	uart_port_lock_irqsave(port, &f);
	WRITE_ONCE(port->ops, old_ops);
	uart_port_unlock_irqrestore(port, f);
	synchronize_rcu();
	timer_delete_sync(&idle);
	spin_lock_irqsave(&lk, f);
	wake(true);
	spin_unlock_irqrestore(&lk, f);
	msleep(20);
	iounmap(gpc8);
	put_device(dev);
	pr_info("kxbtlpm: off, BT_WAKE high again (%u up, %u down)\n", ups, downs);
}
module_init(kxbtlpm_init);
module_exit(kxbtlpm_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kxbtlpm: BT_WAKE low while the Bluetooth UART is idle");
