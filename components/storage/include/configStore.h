#pragma once

#include <cstdint>

#include "signConfig.h"

/**
 * Persistent storage (NVS flash) for the remotely managed configuration.
 */

/** Initialise NVS. Call once before the other functions. */
bool storageInit();

/**
 * Load the stored configuration.
 *
 * @param[out] cfg Receives the stored configuration, or the built-in defaults
 * when nothing valid is stored.
 * @return true when a stored configuration was loaded.
 */
bool configLoad(SignConfig& cfg);

bool configSave(const SignConfig& cfg);

/** Forget the stored configuration, the next configLoad() yields defaults. */
void configErase();

/** Id of the last remote command that was executed, 0 when none. */
uint32_t lastCommandIdLoad();

void lastCommandIdSave(uint32_t id);
