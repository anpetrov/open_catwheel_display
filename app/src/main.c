#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(open_catwheel, LOG_LEVEL_DBG);

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/socket.h>
#include <zephyr/random/random.h>
#include <zephyr/settings/settings.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>

#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/util.h>
#include <zephyr/types.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "config.h"
#include "low_power.h"
#include "mqtt_client.h"

int test_display(void);
void draw_text_basic(char *string);


static struct mqtt_client client_ctx;

int main(void) {


  printk("hi there\n");
  low_power_enable();

  int rc = app_mqtt_init(&client_ctx);
  if (rc != 0) {
     LOG_ERR("failed to setup mqtt!");
     return rc;
  }

  while (1) {
    app_mqtt_connect(&client_ctx);
    app_mqtt_run(&client_ctx);
  }

  return 0;
}

void app_handle_command(char *topic, char *payload)
{
    draw_text_basic(payload);
}