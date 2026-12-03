/**
 * @file aesdchar.c
 * @brief Functions and data related to the AESD char driver implementation
 *
 * Based on the implementation of the "scull" device driver, found in
 * Linux Device Drivers example code.
 *
 * @author Dan Walkes
 * @date 2019-10-22
 * @copyright Copyright (c) 2019
 *
 */

#include "aesdchar.h"
#include "pdebug.h"

#include <linux/module.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/fs.h> // file_operations
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

int aesd_major =   0; // use dynamic major
int aesd_minor =   0;

MODULE_AUTHOR("Curt Nichols"); /** TODOx: fill in your name **/
MODULE_LICENSE("Dual BSD/GPL");

struct aesd_dev aesd_device;

static void init_buffer_entry(
    struct aesd_buffer_entry *entry,
    const char *value,
    size_t size)
{
    entry->size = size;
    entry->buffptr = kmalloc(size, GFP_KERNEL);
    memcpy((void*)entry->buffptr, value, size);
}

static inline void free_buffer_entry(struct aesd_buffer_entry *entry) 
{
    kfree(entry->buffptr);
    memset(entry, 0, sizeof(*entry));
}

static void free_all_buffer_entries(struct aesd_circular_buffer *buffer)
{
    uint8_t index;
    struct aesd_buffer_entry *entry;
    
    AESD_CIRCULAR_BUFFER_FOREACH(entry,buffer,index) {
        free_buffer_entry(entry);
   }
 }

/*
 * Returns: <0 on failure, 0 on success, >0 on continuation
 */
static int build_command(
    struct aesd_state *pstate,
    const char __user *input,
    size_t count,
    size_t *pcommand_size)
{
    int retval;
    *pcommand_size = 0;

    if (count == 0) {
        retval = 1;
    }
    else {
        aesd_command_builder_t *pbuilder = &pstate->command_builder;

        ssize_t available = pbuilder->capacity - pbuilder->content_size;
        if (available <= count) {
            retval = -ENOMEM;
        }
        else {
            char *pdest = pbuilder->pbuffer + pbuilder->content_size;
            unsigned long cb_not_copied = copy_from_user(pdest, input, count);

            if (cb_not_copied == 0) {
                pbuilder->content_size += count;

                const char *pLF = strnchr(pdest, count, '\n');
                if (pLF) {
                    *pcommand_size = (pdest - pbuilder->pbuffer) + 1;
                    retval = 0;
                }
                else {
                    retval = 1;
                }
            }
            else {
                retval = -1;
            }
        }
    }

    return retval;
}

static void clear_command(struct aesd_state *pstate) {
    aesd_command_builder_t *pbuilder = &pstate->command_builder;

    size_t cb_to_move = pbuilder->content_size - pbuilder->command_size;
    memmove(pbuilder->pbuffer, pbuilder->pbuffer + pbuilder->command_size, cb_to_move);
    pbuilder->pbuffer[cb_to_move] = '\0';

    pbuilder->content_size -= pbuilder->command_size;
}

static int aesd_open(struct inode *inode, struct file *filp)
{
    PDEBUG("open");

	struct aesd_dev *dev;

	dev = container_of(inode->i_cdev, struct aesd_dev, cdev);
	filp->private_data = &aesd_device;
    
    return 0;
}

static void aesd_cleanup_module(void);

static int aesd_release(struct inode *inode, struct file *filp)
{
    PDEBUG("release");
    /**
     * TODOx: handle release
     */
    aesd_cleanup_module();

    return 0;
}

static ssize_t aesd_read(struct file *filp, char __user *buf, size_t count,
                loff_t *f_pos)
{
    ssize_t retval = 0;
    PDEBUG("read %zu bytes with offset %lld",count,*f_pos);

    struct aesd_dev *dev = filp->private_data;
    struct aesd_circular_buffer *pbuffer = &dev->state.buffer;

    retval = mutex_lock_interruptible(&dev->state.mutex);
    if (retval) goto no_lock;

    ssize_t entry_offset;

    struct aesd_buffer_entry *pentry =
        aesd_circular_buffer_find_entry_offset_for_fpos(
            pbuffer,
            *f_pos,
            &entry_offset);
    ssize_t available = pentry->size - entry_offset;
    if (available <= 0) {
        retval = 0;
    }
    else {
        count = min(count, available);
        unsigned long cb_not_copied =
            copy_to_user(buf, pentry->buffptr + entry_offset, count);
        ssize_t copied = count - cb_not_copied;

        *f_pos = *f_pos - copied;
        retval = copied;
    }

    mutex_unlock(&dev->state.mutex);
    return retval;

no_lock:
    PDEBUG("read: lock failed");
    return retval;
}

static ssize_t aesd_write(struct file *filp, const char __user *buf, size_t count,
                loff_t *f_pos)
{
    ssize_t retval = -ENOMEM;
    PDEBUG("write %zu bytes with offset %lld",count,*f_pos);

    struct aesd_dev *dev = filp->private_data;
    struct aesd_circular_buffer *pbuffer = &dev->state.buffer;

    retval = mutex_lock_interruptible(&dev->state.mutex);
    if (retval) goto no_lock;

    size_t command_size;
    retval = build_command(&dev->state, buf, count, &command_size);
    if (retval == 0) {
        // copy full command
        struct aesd_buffer_entry entry;
        init_buffer_entry(&entry, dev->state.command_builder.pbuffer, command_size);
        aesd_circular_buffer_add_entry(pbuffer, &entry); // yields ownership to callee

        clear_command(&dev->state);

        retval = count;
    }
    else if (retval > 0) {
        retval = 0;
    }

    mutex_unlock(&dev->state.mutex);
    return retval;

no_lock:
    PDEBUG("write: lock failed");
    return retval;
}

struct file_operations aesd_fops = {
    .owner =    THIS_MODULE,
    .read =     aesd_read,
    .write =    aesd_write,
    .open =     aesd_open,
    .release =  aesd_release,
};

static int aesd_setup_cdev(struct aesd_dev *dev)
{
    int err, devno = MKDEV(aesd_major, aesd_minor);

    cdev_init(&dev->cdev, &aesd_fops);
    dev->cdev.owner = THIS_MODULE;
    dev->cdev.ops = &aesd_fops;
    err = cdev_add (&dev->cdev, devno, 1);
    if (err) {
        printk(KERN_ERR "Error %d adding aesd cdev", err);
    }
    return err;
}

static int aesd_state_init(aesd_state_t *state)
{
    aesd_circular_buffer_init(&state->buffer);
    mutex_init(&state->mutex);
    size_t command_buffer_size = 4000;
    state->command_builder.capacity = command_buffer_size;
    state->command_builder.content_size = 0;
    state->command_builder.command_size = 0;
    state->command_builder.pbuffer = kmalloc(command_buffer_size, GFP_KERNEL);
    if (!state->command_builder.pbuffer) goto nomem;

    return 0;

nomem:
    mutex_destroy(&state->mutex);
    return -ENOMEM;
}

static int aesd_state_clean_up(aesd_state_t *state)
{
    mutex_destroy(&state->mutex);
    free_all_buffer_entries(&state->buffer);
    kfree(state->command_builder.pbuffer);

    return 0;
}

static int aesd_init_module(void)
{
    dev_t dev = 0;
    int result;
    result = alloc_chrdev_region(&dev, aesd_minor, 1,
            "aesdchar");
    aesd_major = MAJOR(dev);
    if (result < 0) {
        printk(KERN_WARNING "Can't get major %d\n", aesd_major);
        return result;
    }
    memset(&aesd_device,0,sizeof(struct aesd_dev));

    /**
     * TODOx: initialize the AESD specific portion of the device
     */

    aesd_state_init(&aesd_device.state);
    result = aesd_setup_cdev(&aesd_device);

    if( result ) {
        aesd_state_clean_up(&aesd_device.state);
        unregister_chrdev_region(dev, 1);
    }
    return result;

}

static void aesd_cleanup_module(void)
{
    dev_t devno = MKDEV(aesd_major, aesd_minor);

    cdev_del(&aesd_device.cdev);

    /**
     * TODOx: cleanup AESD specific portions here as necessary
     */
    aesd_state_clean_up(&aesd_device.state);
    unregister_chrdev_region(devno, 1);
}



module_init(aesd_init_module);
module_exit(aesd_cleanup_module);
