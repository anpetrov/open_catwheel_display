#ifndef FAKE_LOG_H
#define FAKE_LOG_H

#include <stdio.h>
#include <zephyr/sys/util.h>

static unsigned int log_hits;
static char log_buf[256];

struct log_rec {
	const char *msg;
};

static struct log_rec last_log;

#define LOG_MODULE_REGISTER(...)
#define LOG_MODULE_DECLARE(...)

#define LOG_ERR(fmt, ...)                                               \
	do {                                                            \
		log_hits++;                                             \
		snprintf(log_buf, sizeof(log_buf), fmt, ##__VA_ARGS__); \
		last_log.msg = log_buf;                                 \
	} while (0)

#define LOG_WRN(fmt, ...)                                               \
	do {                                                            \
		log_hits++;                                             \
		snprintf(log_buf, sizeof(log_buf), fmt, ##__VA_ARGS__); \
		last_log.msg = log_buf;                                 \
	} while (0)

#define LOG_INF(...)
#define LOG_DBG(...)

#endif
