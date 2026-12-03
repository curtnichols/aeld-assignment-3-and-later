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

static int init_buffer_entry(
    struct aesd_buffer_entry *entry,
    const char *value,
    size_t size)
{
    char *new_buffer = kmalloc(size, GFP_KERNEL);
    if (new_buffer) {
        entry->buffptr = new_buffer;
        entry->size = size;
        memcpy((void*)entry->buffptr, value, size);
        return 0;
    }
    else {
        return -ENOMEM;
    }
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

 static int update_pbuilder_capacity(
    aesd_command_builder_t *pbuilder,
    size_t new_value_size)
{
    ssize_t available = pbuilder->capacity - pbuilder->content_size;
    if (new_value_size <= available) {
        return 0;
    }

    size_t new_alloc_size = pbuilder->content_size + new_value_size + 1000;
    char *pnew = krealloc(pbuilder->pbuffer, new_alloc_size, GFP_KERNEL);
    if (pnew) {
        pbuilder->pbuffer = pnew;
        pbuilder->capacity = new_alloc_size;
        return 0;
    }
    else {
        return -ENOMEM;
    }
}

/*
 * Returns: <0 on failure, 0 on success, >0 on continuation
 */
static int build_command(
    struct aesd_state *pstate,
    const char **input,
    size_t *count,
    size_t *pcommand_size)
{
    int retval;
    *pcommand_size = 0;

    if (*count == 0) {
        retval = 1;
    }
    else {
        aesd_command_builder_t *pbuilder = &pstate->command_builder;

        retval = update_pbuilder_capacity(pbuilder, *count);
        if (!retval) {
            char *pdest = pbuilder->pbuffer + pbuilder->content_size;

            const char *pLF = memchr(*input, '\n', *count);
            if (pLF) {
                size_t input_used = (pLF - *input) + 1;
                memcpy(pdest, *input, input_used);

                pbuilder->content_size += input_used;
                pbuilder->command_size = pbuilder->content_size;
                *pcommand_size = pbuilder->command_size;
                *input += input_used;
                *count -= input_used;
                retval = 0;
            }
            else {
                memcpy(pdest, *input, *count);
                pbuilder->content_size += *count;
                *input += *count;
                *count = 0;
                retval = 1;
            }
        }
    }

    return retval;
}

static void clear_command(struct aesd_state *pstate) {
    aesd_command_builder_t *pbuilder = &pstate->command_builder;

    size_t cb_to_move = pbuilder->content_size - pbuilder->command_size;
    memmove(pbuilder->pbuffer, pbuilder->pbuffer + pbuilder->command_size, cb_to_move);

    pbuilder->content_size -= pbuilder->command_size;
}

static int aesd_open(struct inode *inode, struct file *filp)
{
    PDEBUG("open");

	// struct aesd_dev *dev;

	// dev = container_of(inode->i_cdev, struct aesd_dev, cdev);
	filp->private_data = &aesd_device;
    
    return 0;
}

static int aesd_release(struct inode *inode, struct file *filp)
{
    PDEBUG("release");
    /**
     * TODOx: handle release
     */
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
    if (pentry) {
        ssize_t available = pentry->size - entry_offset;
        if (available <= 0) {
            retval = 0;
        }
        else {
            count = min(count, available);
            unsigned long cb_not_copied =
                copy_to_user(buf, pentry->buffptr + entry_offset, count);
            ssize_t copied = count - cb_not_copied;

            if (cb_not_copied && copied == 0) {
                retval = -EFAULT;
            }
            else {
                *f_pos += copied;
                retval = copied;
            }
        }
    }
    else {
        retval = 0;
    }

    mutex_unlock(&dev->state.mutex);
    PDEBUG("read: unlocked; retval=%zd", retval);
    return retval;

no_lock:
    PDEBUG("read: lock failed");
    return retval;
}

static ssize_t aesd_write(struct file *filp, const char __user *buf, size_t count,
                loff_t *f_pos)
{
    if (count == 0) {
        return 0;
    }

    ssize_t retval = -ENOMEM;
    PDEBUG("write %zu bytes with offset %lld",count,*f_pos);

    struct aesd_dev *dev = filp->private_data;
    struct aesd_circular_buffer *pbuffer = &dev->state.buffer;

    char *input = kmalloc(count, GFP_KERNEL);
    if (!input) {
        retval = -ENOMEM;
        goto no_mem;
    }

    retval = mutex_lock_interruptible(&dev->state.mutex);
    if (retval) {
        PDEBUG("write: lock failed");
        goto no_lock;
    }

    unsigned long cb_not_copied = copy_from_user(input, buf, count);
    if (cb_not_copied) {
        retval = -EFAULT;
    }
    else {
        size_t command_size;
        bool completed_command;
        const char *command_input = input;
        size_t remaining_input = count;

        do {
            completed_command = false;

            retval = build_command(&dev->state, &command_input, &remaining_input, &command_size);
            if (retval == 0) {
                // copy full command
                struct aesd_buffer_entry entry;

                retval = init_buffer_entry(&entry, dev->state.command_builder.pbuffer, command_size);
                if (!retval) {
                    aesd_circular_buffer_add_entry(pbuffer, &entry); // yields ownership to callee

                    clear_command(&dev->state);

                    retval = count;
                    completed_command = true;
                }
            }
            else if (retval > 0) {
                retval = count;
            }
        } while (completed_command);
    }

    mutex_unlock(&dev->state.mutex);
    kfree(input);
    return retval;

no_lock:
    kfree(input);
no_mem:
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
    int retval;

    retval = alloc_chrdev_region(&dev, aesd_minor, 1,
            "aesdchar");
    aesd_major = MAJOR(dev);
    if (retval < 0) {
        printk(KERN_WARNING "Can't get major %d\n", aesd_major);
        goto alloc_chrdev_region_fail;
    }

    /**
     * TODOx: initialize the AESD specific portion of the device
     */

    memset(&aesd_device,0,sizeof(struct aesd_dev));

    retval = aesd_state_init(&aesd_device.state);
    if (retval) goto aesd_state_init_fail;

    retval = aesd_setup_cdev(&aesd_device);
    if (retval) {
        PDEBUG("aesd_setup_cdev failed");
        goto aesd_setup_cdev_fail;
    }

    return retval;

aesd_setup_cdev_fail:
    aesd_state_clean_up(&aesd_device.state);

aesd_state_init_fail:
    unregister_chrdev_region(dev, 1);

alloc_chrdev_region_fail:
    return retval;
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
