#include <linux/cdev.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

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
  struct mutex rlock;
  struct mutex wlock;
  spinlock_t slock;
  wait_queue_head_t rq;
  wait_queue_head_t wq;
};

static struct sbpipe_dev devs[NUM_DEVICES];
static dev_t devt_base;
static struct class *sbclass;

static int sbpipe_open(struct inode *inode, struct file *filp) {
  struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

  filp->private_data = dev;
  if (filp->f_mode & FMODE_WRITE) {
    spin_lock(&dev->slock);
    WRITE_ONCE(dev->writers, dev->writers + 1);
    spin_unlock(&dev->slock);
  }
  return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp) {
  struct sbpipe_dev *dev = filp->private_data;
  bool last_writer = false;

  if (filp->f_mode & FMODE_WRITE) {
    spin_lock(&dev->slock);
    WRITE_ONCE(dev->writers, dev->writers - 1);
    last_writer = (dev->writers == 0);
    spin_unlock(&dev->slock);
    if (last_writer)
      wake_up_interruptible_all(&dev->rq);
  }
  return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *buf, size_t count,
                           loff_t *ppos) {
  struct sbpipe_dev *dev = filp->private_data;
  size_t avail, head, n, first, second;
  unsigned int writers;

  if (count == 0)
    return 0;

  for (;;) {
    if (mutex_lock_interruptible(&dev->rlock))
      return -ERESTARTSYS;

    spin_lock(&dev->slock);
    avail = dev->count;
    head = dev->head;
    writers = dev->writers;
    spin_unlock(&dev->slock);

    if (avail > 0)
      break;

    mutex_unlock(&dev->rlock);
    if (writers == 0)
      return 0;
    if (filp->f_flags & O_NONBLOCK)
      return -EAGAIN;
    if (wait_event_interruptible(dev->rq, READ_ONCE(dev->count) > 0 ||
                                              READ_ONCE(dev->writers) == 0))
      return -ERESTARTSYS;
  }

  n = min_t(size_t, count, avail);
  first = min_t(size_t, n, capacity - head);
  second = n - first;

  if (copy_to_user(buf, dev->buf + head, first) ||
      (second > 0 && copy_to_user(buf + first, dev->buf, second))) {
    mutex_unlock(&dev->rlock);
    return -EFAULT;
  }

  spin_lock(&dev->slock);
  WRITE_ONCE(dev->head, (head + n) % capacity);
  WRITE_ONCE(dev->count, dev->count - n);
  spin_unlock(&dev->slock);
  mutex_unlock(&dev->rlock);

  wake_up_interruptible_all(&dev->wq);
  return n;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *buf,
                            size_t count, loff_t *ppos) {
  struct sbpipe_dev *dev = filp->private_data;
  size_t need, space, tail, n, first, second;

  if (count == 0)
    return 0;

  need = (count <= 64 && count <= capacity) ? count : 1;

  for (;;) {
    if (mutex_lock_interruptible(&dev->wlock))
      return -ERESTARTSYS;

    spin_lock(&dev->slock);
    space = capacity - dev->count;
    tail = dev->tail;
    spin_unlock(&dev->slock);

    if (space >= need)
      break;

    mutex_unlock(&dev->wlock);
    if (filp->f_flags & O_NONBLOCK)
      return -EAGAIN;
    if (wait_event_interruptible(dev->wq,
                                 capacity - READ_ONCE(dev->count) >= need))
      return -ERESTARTSYS;
  }

  n = min_t(size_t, count, space);
  first = min_t(size_t, n, capacity - tail);
  second = n - first;

  if (copy_from_user(dev->buf + tail, buf, first) ||
      (second > 0 && copy_from_user(dev->buf, buf + first, second))) {
    mutex_unlock(&dev->wlock);
    return -EFAULT;
  }

  spin_lock(&dev->slock);
  WRITE_ONCE(dev->tail, (tail + n) % capacity);
  WRITE_ONCE(dev->count, dev->count + n);
  spin_unlock(&dev->slock);
  mutex_unlock(&dev->wlock);

  wake_up_interruptible_all(&dev->rq);
  return n;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait) {
  struct sbpipe_dev *dev = filp->private_data;
  __poll_t mask = 0;

  poll_wait(filp, &dev->rq, wait);
  poll_wait(filp, &dev->wq, wait);

  spin_lock(&dev->slock);
  if (dev->count > 0)
    mask |= EPOLLIN | EPOLLRDNORM;
  if (dev->writers == 0)
    mask |= EPOLLHUP;
  if (capacity - dev->count > 0)
    mask |= EPOLLOUT | EPOLLWRNORM;
  spin_unlock(&dev->slock);

  return mask;
}

static const struct file_operations sbpipe_fops = {
    .owner = THIS_MODULE,
    .open = sbpipe_open,
    .release = sbpipe_release,
    .read = sbpipe_read,
    .write = sbpipe_write,
    .poll = sbpipe_poll,
};

static int __init sbpipe_init(void) {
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
    mutex_init(&devs[i].rlock);
    mutex_init(&devs[i].wlock);
    spin_lock_init(&devs[i].slock);
    init_waitqueue_head(&devs[i].rq);
    init_waitqueue_head(&devs[i].wq);

    cdev_init(&devs[i].cdev, &sbpipe_fops);
    devs[i].cdev.owner = THIS_MODULE;
    ret = cdev_add(&devs[i].cdev, devs[i].devt, 1);
    if (ret < 0) {
      mutex_destroy(&devs[i].rlock);
      mutex_destroy(&devs[i].wlock);
      kfree(devs[i].buf);
      goto err_devices;
    }

    d = device_create(sbclass, NULL, devs[i].devt, NULL, "sbpipe%d", i);
    if (IS_ERR(d)) {
      ret = PTR_ERR(d);
      cdev_del(&devs[i].cdev);
      mutex_destroy(&devs[i].rlock);
      mutex_destroy(&devs[i].wlock);
      kfree(devs[i].buf);
      goto err_devices;
    }
  }

  pr_info("sbpipe: loaded (major=%u, capacity=%u)\n", MAJOR(devt_base),
          capacity);
  return 0;

err_devices:
  while (--i >= 0) {
    device_destroy(sbclass, devs[i].devt);
    cdev_del(&devs[i].cdev);
    mutex_destroy(&devs[i].rlock);
    mutex_destroy(&devs[i].wlock);
    kfree(devs[i].buf);
  }
  class_destroy(sbclass);
err_region:
  unregister_chrdev_region(devt_base, NUM_DEVICES);
  return ret;
}

static void __exit sbpipe_exit(void) {
  int i;

  for (i = 0; i < NUM_DEVICES; i++) {
    device_destroy(sbclass, devs[i].devt);
    cdev_del(&devs[i].cdev);
    mutex_destroy(&devs[i].rlock);
    mutex_destroy(&devs[i].wlock);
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
