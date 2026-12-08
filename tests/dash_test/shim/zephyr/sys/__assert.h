#ifndef FAKE_ASSERT_H
#define FAKE_ASSERT_H

#include <stdio.h>
#include <stdlib.h>

/* Aborts on violation like the real Zephyr assert, so descriptor misuse
 * fails the host suite loudly instead of passing silently. */
#define __ASSERT(cond, msg, ...)                                       \
	do {                                                           \
		if (!(cond)) {                                         \
			fprintf(stderr, "ASSERT %s:%d: " msg "\n",     \
				__FILE__, __LINE__, ##__VA_ARGS__);    \
			abort();                                       \
		}                                                      \
	} while (0)

#define __ASSERT_NO_MSG(cond) __ASSERT(cond, "assert failed")

#endif
