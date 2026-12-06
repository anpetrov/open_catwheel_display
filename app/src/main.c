#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(open_catwheel, LOG_LEVEL_DBG);

#include "low_power.h"
#include "mqtt_client.h"

void draw_text_basic(char *string);

static struct mqtt_client client_ctx;

int main(void)
{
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
