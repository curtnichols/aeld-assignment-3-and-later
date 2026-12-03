/*
 * aesdchar.h
 *
 *  Created on: Oct 23, 2019
 *      Author: Dan Walkes
 */

#ifndef AESD_CHAR_DRIVER_AESDCHAR_H_
#define AESD_CHAR_DRIVER_AESDCHAR_H_

#include "aesd-circular-buffer.h"

#include <linux/cdev.h>
#include <linux/mutex.h>
#include "pdebug.h"

typedef struct aesd_command_builder
{
    char *pbuffer;
    size_t capacity;
    size_t content_size;
    size_t command_size;
} aesd_command_builder_t;


typedef struct aesd_state
{
    /**
     * TODOx: Add structure(s) and locks needed to complete assignment requirements
     */
    struct aesd_circular_buffer buffer;
    struct mutex mutex;
    aesd_command_builder_t command_builder;
} aesd_state_t;

struct aesd_dev
{
    aesd_state_t state;
    struct cdev cdev;     /* Char device structure      */
};


#endif /* AESD_CHAR_DRIVER_AESDCHAR_H_ */
