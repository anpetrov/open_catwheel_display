#ifndef FAKE_PRINTK_H
#define FAKE_PRINTK_H

#include <stdio.h>
#include <stdarg.h>
#include <stddef.h>

#define printk printf

static inline int snprintk(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int ret;

	va_start(ap, fmt);
	ret = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return ret;
}

#endif
