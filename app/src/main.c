#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(open_catwheel, LOG_LEVEL_DBG);

#include <string.h>

#include "dashboard.h"
#include "display.h"
#include "low_power.h"
#include "mqtt_client.h"

static struct mqtt_client client_ctx;

/*
 * Kept between messages: Home Assistant may publish only the number
 * that just changed, and a partial payload must not blank the rest of
 * the panel. dashboard_parse() only writes the fields a payload
 * actually carried.
 */
static struct dashboard_data dash;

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
	size_t len = strlen(payload);

	/*
	 * A JSON object gets the dashboard -- steps and weight big,
	 * the cats small. Anything else keeps the old
	 * big-centred-string rendering.
	 *
	 * The MQTT buffer is handed to the parser directly: every
	 * dashboard field is a token type that only records a span of
	 * text, so json_obj_parse() never edits the buffer in place.
	 *
	 * JSON that does not parse falls through to the text
	 * renderer, so a bad payload is visible on the panel instead
	 * of the display silently keeping yesterday's numbers.
	 */
	if (dashboard_is_json(payload, len)) {
		if (dashboard_parse(payload, len, &dash) == 0) {
			draw_dashboard(&dash);
			return;
		}
	}

	draw_text_basic(payload);
}
