/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */
#ifndef XBASE_TASK_PRIVATE_H
#define XBASE_TASK_PRIVATE_H

#include <x/base/task.h>

/* Internal offloads need a cancellation handle only until their worker
 * returns. Retire that handle under the offload lock before returning.
 * The worker recycles the slot directly, without a group-wide wait. */
XCAPI_LOCAL(xTask) task_submit_detached(xTaskGroup group, xTaskFunc fn, void *arg);

#endif /* XBASE_TASK_PRIVATE_H */
