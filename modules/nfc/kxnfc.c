// SPDX-License-Identifier: GPL-2.0
/*
 * kxnfc - NFC (NXP SN220) on the Galaxy S22 Ultra (b0s) for mainline 6.17: character device /dev/pn547 for the NXP NFC HAL.
 *
 * Own small driver; behaviour and ioctl numbers from Samsung/NXP's published drivers/nfc/nxp.
 *   supply  : S2MPS25 LDO23 (1.8 V), over ACPM, at load; put back as found at unload
 *   enable  : S2MPS26 switch pin 10, output, level over the AP's VGPIO word 0x15820834 (value bit 2, enable bit 6)
 *   data    : I2C 0x28, the chip raises gpa2-3 when it has something to say
 * Firmware download is refused. No secure element control: the eSE calls only answer "nothing to do".
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define BUF_MAX		(3 + 255)
/* magic E9; the HAL uses a 4 byte size, the published driver 8: only the number counts here */
#define NFC_SET_PWR	0x01
#define ESE_SET_PWR	0x02
#define ESE_GET_PWR	0x03
#define NFC_GET_GPIO	0x05

static int debug;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "1 = calls and message heads (never card contents)");

/* ---- ACPM PMIC access, channel 2, as in kxbt ---- */
#define SRAM_PA		0x02060000
#define SRAM_SZ		0x50000
#define INITDATA	0xF800
#define MBOX_PA		0x15900000
#define CH		2
#define SID_S25		0		/* S2MPS25: supplies */
#define SID_S26		1		/* S2MPS26: switch pins */
#define LDO23		0xCF		/* bank 5: [7:6] enable, [5:0] voltage; 5.10 runs it at D8 */
#define LDO23_ON	0xD8
#define PIN		10
#define PIN_SET		(0x12 + PIN)	/* bank 0x0B; 5.10 value 49: output, pull-down, drive 1 */
#define PIN_ON		0x49
#define PIN_STAT	(0x0E + PIN / 8)
#define VGPIO_PA	0x15820834

static void __iomem *sram, *mbox, *vgpio;
static u32 qlen, mlen, tx_rear_o, tx_front_o, tx_base_o, rx_front_o, rx_base_o;
static u8 seq = 40;

static int xfer(u8 sid, u8 bank, u8 reg, bool write, u8 wval, u8 *rval)
{
	void __iomem *txf = sram + rx_front_o, *txb = sram + rx_base_o;
	void __iomem *rxr = sram + tx_rear_o, *rxf = sram + tx_front_o, *rxb = sram + tx_base_o;
	u32 cmd[4] = { 0 }, front, idx, r, f, w0, w1;
	ktime_t to;

	if (++seq >= 64)
		seq = 1;
	cmd[0] = ((u32)seq << 16) | ((u32)bank << 8) | reg;
	cmd[1] = ((u32)(sid & 0xF) << 24) | (write ? (((u32)wval << 8) | 1) : 0);
	cmd[3] = (u32)ktime_to_ms(ktime_get());
	front = readl(txf);
	idx = (front + 1) % qlen;
	__iowrite32_copy(txb + mlen * front, cmd, 4);
	writel(idx, txf);
	writel(BIT(CH) << 16, mbox + 0x08);
	to = ktime_add_ms(ktime_get(), 100);
	do {
		r = readl(rxr);
		f = readl(rxf);
		while (r != f) {
			w0 = readl(rxb + mlen * r);
			w1 = readl(rxb + mlen * r + 4);
			r = (r + 1) % qlen;
			writel(r, rxr);
			if (((w0 >> 16) & 0x3f) == seq) {
				if (rval)
					*rval = (w1 >> 8) & 0xff;
				return (w1 >> 24) & 0xff;
			}
		}
		udelay(20);
	} while (ktime_before(ktime_get(), to));
	return -ETIMEDOUT;
}

static int acpm_init(void)
{
	u32 chans, nch, i;
	void __iomem *c;

	sram = ioremap(SRAM_PA, SRAM_SZ);
	mbox = ioremap(MBOX_PA, 0x1000);
	vgpio = ioremap(VGPIO_PA, 4);
	if (!sram || !mbox || !vgpio)
		return -ENOMEM;
	chans = readl(sram + INITDATA + 8);
	nch = readl(sram + INITDATA + 24);
	if (!chans || chans >= SRAM_SZ || nch > 32 || CH >= nch)
		return -EINVAL;
	for (i = 0; i < nch; i++) {
		c = sram + chans + i * 72;
		if (readl(c) != CH)
			continue;
		rx_front_o = readl(c + 20); rx_base_o = readl(c + 24);
		tx_rear_o = readl(c + 40); tx_front_o = readl(c + 44); tx_base_o = readl(c + 48);
		qlen = readl(c + 52); mlen = readl(c + 56);
		break;
	}
	if (!qlen || qlen > 64 || mlen < 16 || mlen > 64 || rx_base_o >= SRAM_SZ || tx_base_o >= SRAM_SZ)
		return -EINVAL;
	return 0;
}

static void acpm_exit(void)
{
	if (sram)
		iounmap(sram);
	if (mbox)
		iounmap(mbox);
	if (vgpio)
		iounmap(vgpio);
}

/* ---- power ---- */
static bool ven;
static u8 ldo_was = LDO23_ON, pin_was = 0x09;	/* as found, put back at unload (LDO23 also feeds the rear light sensor) */

static void ven_set(bool on)
{
	if (ven == on)
		return;
	writel((readl(vgpio) & ~BIT(PIN % 4)) | (on ? BIT(PIN % 4) : 0) | BIT(PIN % 4 + 4), vgpio);
	ven = on;
	usleep_range(15000, 15100);	/* NXP: NFC_GPIO_SET_WAIT_TIME_US */
}

static void show(const char *tag)
{
	u8 l = 0, s = 0, st = 0;
	int a = xfer(SID_S25, 5, LDO23, false, 0, &l), b = xfer(SID_S26, 0x0B, PIN_SET, false, 0, &s);
	int c = xfer(SID_S26, 0x0B, PIN_STAT, false, 0, &st);

	pr_info("kxnfc: [%s] LDO23 %02x (%d) pin set %02x (%d) level %d (%d) vgpio %08x\n", tag, l, a, s, b, (st >> (PIN % 8)) & 1, c, readl(vgpio));
}

static int power_up(void)
{
	u8 l = 0, s = 0;

	show("before");
	if (xfer(SID_S25, 5, LDO23, false, 0, &l) || xfer(SID_S26, 0x0B, PIN_SET, false, 0, &s))
		return -EIO;
	/* only from the state we know: right voltage code, off or on */
	if ((l & 0x3F) != (LDO23_ON & 0x3F)) {
		pr_err("kxnfc: LDO23 has another voltage code (%02x), nothing written\n", l);
		return -EINVAL;
	}
	ldo_was = l;
	pin_was = s;
	/* enable pin low before the supply comes */
	writel((readl(vgpio) & ~BIT(PIN % 4)) | BIT(PIN % 4 + 4), vgpio);
	if (xfer(SID_S26, 0x0B, PIN_SET, true, PIN_ON, NULL) || xfer(SID_S25, 5, LDO23, true, LDO23_ON, NULL))
		return -EIO;
	msleep(20);
	show("supply on");
	return 0;
}

static void power_down(void)
{
	ven = true;
	ven_set(false);
	xfer(SID_S26, 0x0B, PIN_SET, true, pin_was, NULL);
	if (ldo_was != LDO23_ON)
		xfer(SID_S25, 5, LDO23, true, ldo_was, NULL);
	show("off");
}

/* ---- device ---- */
struct nfc {
	struct i2c_client *cl;
	struct gpio_desc *irq_gpio;
	int irq, users;
	bool irq_on, release;
	spinlock_t lock;
	wait_queue_head_t wq;
	struct mutex rd, wr, ref;
	u8 rbuf[BUF_MAX], wbuf[BUF_MAX];
	unsigned long irqs, reads, writes, errs;
};
static struct nfc *nfc;

static void irq_enable(struct nfc *n, bool on)
{
	unsigned long f;

	spin_lock_irqsave(&n->lock, f);
	if (on != n->irq_on) {
		n->irq_on = on;
		if (on)
			enable_irq(n->irq);
		else
			disable_irq_nosync(n->irq);
	}
	spin_unlock_irqrestore(&n->lock, f);
}

static irqreturn_t nfc_irq(int irq, void *data)
{
	struct nfc *n = data;

	n->irqs++;
	irq_enable(n, false);
	wake_up(&n->wq);
	return IRQ_HANDLED;
}

static bool line(struct nfc *n)
{
	return gpiod_get_raw_value(n->irq_gpio);
}

static ssize_t nfc_read(struct file *f, char __user *u, size_t c, loff_t *o)
{
	struct nfc *n = nfc;
	int r;

	c = min_t(size_t, c, BUF_MAX);
	if (!c)
		return -EINVAL;
	mutex_lock(&n->rd);
	while (!line(n)) {
		if (f->f_flags & O_NONBLOCK) {
			r = -EAGAIN;
			goto out;
		}
		irq_enable(n, true);
		r = wait_event_interruptible(n->wq, !READ_ONCE(n->irq_on) || line(n) || READ_ONCE(n->release));
		irq_enable(n, false);
		if (r)
			goto out;
		if (line(n))
			break;
		if (!ven) {
			r = -EIO;
			goto out;
		}
		if (n->release) {
			r = 0;
			goto out;
		}
	}
	r = i2c_master_recv(n->cl, n->rbuf, c);
	if (r <= 0) {
		n->errs++;
		dev_err_ratelimited(&n->cl->dev, "read %zu: %d\n", c, r);
		goto out;
	}
	n->reads++;
	if (debug && c == 3)
		dev_info(&n->cl->dev, "<- %3ph\n", n->rbuf);
	if (copy_to_user(u, n->rbuf, r))
		r = -EFAULT;
out:
	mutex_unlock(&n->rd);
	return r;
}

static ssize_t nfc_write(struct file *f, const char __user *u, size_t c, loff_t *o)
{
	struct nfc *n = nfc;
	int i, r;

	if (!c || c > BUF_MAX)
		return -EINVAL;
	if (!ven)
		return -ENODEV;
	mutex_lock(&n->wr);
	if (copy_from_user(n->wbuf, u, c)) {
		r = -EFAULT;
		goto out;
	}
	/* a waiting message is read first, at most 15 ms */
	for (i = 0; i < 5 && line(n); i++)
		usleep_range(3000, 3100);
	for (i = 0; i < 3; i++) {
		r = i2c_master_send(n->cl, n->wbuf, c);
		if (r > 0)
			break;
		usleep_range(3000, 3100);	/* it sleeps: the first try only wakes it */
	}
	if (r != c) {
		n->errs++;
		dev_err_ratelimited(&n->cl->dev, "write %zu: %d\n", c, r);
		r = r < 0 ? r : -EIO;
	} else {
		n->writes++;
		if (debug)
			dev_info(&n->cl->dev, "-> %*ph len %zu\n", (int)min_t(size_t, c, 3), n->wbuf, c);
	}
out:
	mutex_unlock(&n->wr);
	return r;
}

static long nfc_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct nfc *n = nfc;

	if (debug)
		dev_info(&n->cl->dev, "ioctl %x %lx\n", cmd, arg);
	if (_IOC_TYPE(cmd) != 0xE9)
		return -ENOTTY;
	switch (_IOC_NR(cmd)) {
	case NFC_SET_PWR:
		switch (arg) {
		case 0:			/* off */
			irq_enable(n, false);
			ven_set(false);
			wake_up(&n->wq);
			return 0;
		case 1:			/* on */
			ven_set(true);
			return 0;
		case 5:			/* hard reset */
			ven_set(false);
			ven_set(true);
			return 0;
		case 6:			/* leave firmware download */
			return 0;
		case 2: case 4:
			dev_warn(&n->cl->dev, "firmware download refused\n");
			return -EPERM;
		}
		return -ENOIOCTLCMD;
	case ESE_SET_PWR:
	case ESE_GET_PWR:
		return 0;
	case NFC_GET_GPIO: {
		u32 v = line(n) | (ven ? 1 : 0) << 2 | 2 << 4;	/* no download pin */

		return copy_to_user((void __user *)arg, &v, sizeof(v)) ? -EFAULT : 0;
	}
	}
	return -ENOIOCTLCMD;
}

static int nfc_open(struct inode *i, struct file *f)
{
	mutex_lock(&nfc->ref);
	nfc->users++;
	nfc->release = false;
	mutex_unlock(&nfc->ref);
	return 0;
}

/* a close from another thread must free the thread that waits in read */
static int nfc_flush(struct file *f, fl_owner_t id)
{
	WRITE_ONCE(nfc->release, true);
	wake_up(&nfc->wq);
	mutex_lock(&nfc->rd);
	WRITE_ONCE(nfc->release, false);
	mutex_unlock(&nfc->rd);
	return 0;
}

static int nfc_close(struct inode *i, struct file *f)
{
	mutex_lock(&nfc->ref);
	if (!--nfc->users)
		irq_enable(nfc, false);
	mutex_unlock(&nfc->ref);
	return 0;
}

static const struct file_operations nfc_fops = {
	.owner = THIS_MODULE, .open = nfc_open, .release = nfc_close, .flush = nfc_flush,
	.read = nfc_read, .write = nfc_write, .unlocked_ioctl = nfc_ioctl,
};
static struct miscdevice nfc_misc = { .minor = MISC_DYNAMIC_MINOR, .name = "pn547", .fops = &nfc_fops, .mode = 0660 };

static ssize_t stats_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct nfc *n = nfc;

	return sysfs_emit(buf, "on %d line %d users %d | irqs %lu reads %lu writes %lu errors %lu\n",
			  ven, line(n), n->users, n->irqs, n->reads, n->writes, n->errs);
}
static DEVICE_ATTR_RO(stats);
static struct attribute *nfc_attrs[] = { &dev_attr_stats.attr, NULL };
ATTRIBUTE_GROUPS(nfc);

/* NCI CORE_RESET, keep configuration: only to see that the chip lives */
static int hello(struct nfc *n)
{
	static const u8 rst[4] = { 0x20, 0x00, 0x01, 0x00 };
	u8 b[64];
	int i, k, r = -EIO;

	ven_set(true);
	for (i = 0; i < 5; i++) {
		r = i2c_master_send(n->cl, rst, 4);
		if (r == 4)
			break;
		usleep_range(5000, 6000);
	}
	if (r != 4) {
		dev_err(&n->cl->dev, "chip does not answer: %d\n", r);
		return r < 0 ? r : -EIO;
	}
	for (k = 0; k < 2; k++) {
		for (i = 0; i < 100 && !line(n); i++)
			usleep_range(2000, 2100);
		if (!line(n))
			break;
		r = i2c_master_recv(n->cl, b, 3);
		if (r == 3 && b[2] && b[2] <= sizeof(b) - 3)
			r = i2c_master_recv(n->cl, b + 3, b[2]);
		dev_info(&n->cl->dev, "answer %d: %3ph | %*ph\n", r, b, min_t(int, b[2], 24), b + 3);
	}
	if (!k)
		dev_err(&n->cl->dev, "command taken, but no answer (line stays low)\n");
	return k ? 0 : -ETIMEDOUT;
}

static int nfc_probe(struct i2c_client *cl)
{
	struct device *dev = &cl->dev;
	struct nfc *n = devm_kzalloc(dev, sizeof(*n), GFP_KERNEL);
	int r;

	if (!n)
		return -ENOMEM;
	n->cl = cl;
	spin_lock_init(&n->lock);
	init_waitqueue_head(&n->wq);
	mutex_init(&n->rd);
	mutex_init(&n->wr);
	mutex_init(&n->ref);
	i2c_set_clientdata(cl, n);
	n->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(n->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(n->irq_gpio), "interrupt pin\n");
	r = hello(n);
	ven_set(false);
	if (r)
		return r;
	n->irq = gpiod_to_irq(n->irq_gpio);
	if (n->irq <= 0)
		return -ENXIO;
	r = devm_request_irq(dev, n->irq, nfc_irq, IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN, "kxnfc", n);
	if (r)
		return dev_err_probe(dev, r, "interrupt request\n");
	nfc = n;
	r = misc_register(&nfc_misc);
	if (r)
		return r;
	dev_info(dev, "ready: /dev/pn547\n");
	return 0;
}

static void nfc_remove(struct i2c_client *cl)
{
	misc_deregister(&nfc_misc);
}

static const struct of_device_id nfc_of[] = { { .compatible = "kx,b0s-sn220" }, { } };
MODULE_DEVICE_TABLE(of, nfc_of);
static struct i2c_driver nfc_driver = {
	.driver = { .name = "kxnfc", .of_match_table = nfc_of, .dev_groups = nfc_groups, .suppress_bind_attrs = true },
	.probe = nfc_probe, .remove = nfc_remove,
};

static int __init kxnfc_init(void)
{
	int r = acpm_init();

	if (!r)
		r = power_up();
	if (r)
		goto out;
	r = i2c_add_driver(&nfc_driver);
	if (!r)
		return 0;
	power_down();
out:
	acpm_exit();
	return r;
}

static void __exit kxnfc_exit(void)
{
	i2c_del_driver(&nfc_driver);
	power_down();
	acpm_exit();
}
module_init(kxnfc_init);
module_exit(kxnfc_exit);
MODULE_DESCRIPTION("b0s NFC: NXP SN220 character device for the NXP HAL");
MODULE_LICENSE("GPL");
