/* Host-side stub of <zephyr/logging/log.h>. */
#ifndef FAKE_ZEPHYR_LOG_H
#define FAKE_ZEPHYR_LOG_H

#include <stdio.h>

#ifndef CONFIG_LOG_DEFAULT_LEVEL
#define CONFIG_LOG_DEFAULT_LEVEL 4
#endif

#define LOG_MODULE_REGISTER(...) static const int _log_module __attribute__((unused))
#define LOG_MODULE_DECLARE(...) static const int _log_module __attribute__((unused))

#define LOG_ERR(fmt, ...) fprintf(stderr, "  [err] " fmt "\n", ##__VA_ARGS__)
#define LOG_WRN(fmt, ...) fprintf(stderr, "  [wrn] " fmt "\n", ##__VA_ARGS__)
#define LOG_INF(fmt, ...) fprintf(stderr, "  [inf] " fmt "\n", ##__VA_ARGS__)
#define LOG_DBG(fmt, ...) fprintf(stderr, "  [dbg] " fmt "\n", ##__VA_ARGS__)

#endif /* FAKE_ZEPHYR_LOG_H */
