/* Provisioning commands on the serial console (docs/gateway/nrf52840-dk.md). */
#ifndef CLI_H
#define CLI_H

#include "gw_app.h"
#include "storage.h"

/* Runs one command line against the provisioning record p (RAM copy);
 * "save" stores it and reboots. app may be NULL while unprovisioned. */
void cli_exec(const char *line, prov_t *p, gw_app_t *app);
bool prov_complete(const prov_t *p);

#endif
