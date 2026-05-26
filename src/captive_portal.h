#pragma once

/* Start the captive portal (SoftAP + DNS hijack + HTTP config form).
 * Does not return — calls esp_restart() after the user saves settings. */
void captive_portal_run(void);
