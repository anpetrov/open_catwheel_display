/* Host-side stub of <zephyr/kernel.h>: just enough for dashboard.c. */
#ifndef FAKE_ZEPHYR_KERNEL_H
#define FAKE_ZEPHYR_KERNEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1UL << (n))
#define BUILD_ASSERT(cond, ...) _Static_assert(cond, "" __VA_ARGS__)

#ifndef INT32_MAX
#include <limits.h>
#endif

#endif /* FAKE_ZEPHYR_KERNEL_H */
