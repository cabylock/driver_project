#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/minmax.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/compiler.h>

#define DEVICE_NAME "sbpipe"
#define NUM_DEVICES 2

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);

struct sbpipe_dev {
	struct cdev cdev;
	dev_t devt;
	char *buf;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t rq;
	wait_queue_head_t wq;
};

static struct sbpipe_dev devs[NUM_DEVICES];
static dev_t devt_base;
static struct class *sbclass;

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	filp->private_data = dev;
	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		WRITE_ONCE(dev->writers, dev->writers + 1);
		mutex_unlock(&dev->lock);
	}
	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;

	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_up_interruptible_all(&dev->rq);
		mutex_unlock(&dev->lock);
	}
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t n, first, second;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0;
		}
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		mutex_unlock(&dev->lock);
		if (wait_event_interruptible(dev->rq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	n = min_t(size_t, count, dev->count);
	first = min_t(size_t, n, capacity - dev->head);
	second = n - first;

	if (copy_to_user(buf, dev->buf + dev->head, first)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	if (second > 0 && copy_to_user(buf + first, dev->buf, second)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	WRITE_ONCE(dev->head, (dev->head + n) % capacity);
	WRITE_ONCE(dev->count, dev->count - n);
	mutex_unlock(&dev->lock);
	wake_up_interruptible_all(&dev->wq);
	return n;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t need, space, n, first, second, tail;

	if (count == 0)
		return 0;

	need = (count <= 64 && count <= capacity) ? count : 1;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (capacity - dev->count < need) {
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		mutex_unlock(&dev->lock);
		if (wait_event_interruptible(dev->wq,
					     capacity - READ_ONCE(dev->count) >= need))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	space = capacity - dev->count;
	n = min_t(size_t, count, space);
	tail = dev->tail;
	first = min_t(size_t, n, capacity - tail);
	second = n - first;

	mutex_unlock(&dev->lock);
	if (copy_from_user(dev->buf + tail, buf, first))
		return -EFAULT;
	if (second > 0 && copy_from_user(dev->buf, buf + first, second))
		return -EFAULT;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;
	WRITE_ONCE(dev->tail, (tail + n) % capacity);
	WRITE_ONCE(dev->count, dev->count + n);
	mutex_unlock(&dev->lock);
	wake_up_interruptible_all(&dev->rq);
	return n;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->rq, wait);
	poll_wait(filp, &dev->wq, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->writers == 0)
		mask |= EPOLLHUP;
	if (capacity - dev->count > 0)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	int ret, i;

	if (capacity == 0)
		return -EINVAL;

	ret = alloc_chrdev_region(&devt_base, 0, NUM_DEVICES, DEVICE_NAME);
	if (ret < 0)
		return ret;

	sbclass = class_create(DEVICE_NAME);
	if (IS_ERR(sbclass)) {
		ret = PTR_ERR(sbclass);
		goto err_region;
	}

	for (i = 0; i < NUM_DEVICES; i++) {
		struct device *d;

		devs[i].buf = kmalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].devt = MKDEV(MAJOR(devt_base), i);
		devs[i].head = 0;
		devs[i].tail = 0;
		devs[i].count = 0;
		devs[i].writers = 0;
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].rq);
		init_waitqueue_head(&devs[i].wq);

		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, devs[i].devt, 1);
		if (ret < 0) {
			mutex_destroy(&devs[i].lock);
			kfree(devs[i].buf);
			goto err_devices;
		}

		d = device_create(sbclass, NULL, devs[i].devt, NULL, "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			cdev_del(&devs[i].cdev);
			mutex_destroy(&devs[i].lock);
			kfree(devs[i].buf);
			goto err_devices;
		}
	}

	pr_info("sbpipe: loaded (major=%u, capacity=%u)\n", MAJOR(devt_base), capacity);
	return 0;

err_devices:
	while (--i >= 0) {
		device_destroy(sbclass, devs[i].devt);
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kfree(devs[i].buf);
	}
	class_destroy(sbclass);
err_region:
	unregister_chrdev_region(devt_base, NUM_DEVICES);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = 0; i < NUM_DEVICES; i++) {
		device_destroy(sbclass, devs[i].devt);
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kfree(devs[i].buf);
	}
	class_destroy(sbclass);
	unregister_chrdev_region(devt_base, NUM_DEVICES);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("23020795");
MODULE_DESCRIPTION("sbpipe character driver");
