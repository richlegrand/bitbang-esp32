#ifndef LANDING_SERVER_H
#define LANDING_SERVER_H

#include "esp_err.h"
#include "esp_http_server.h"

/* Start the one-page server and hand back its handle.
 *
 * The handle is the argument bitbang_start wants: passing it selects DIRECT
 * mode, where browser requests are injected into this server with no socket in
 * between. Call after bitbang_init, which is where lwIP comes up. */
esp_err_t landing_server_start(httpd_handle_t *out);

#endif /* LANDING_SERVER_H */
