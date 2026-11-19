#pragma once

/**
 * Firmware updates over the air through the DPTechnics BlueCherry cloud.
 *
 * Usage: blueCherrySetup() once after the modem has started, then
 * blueCherryCheck() from the main loop whenever the network is up. An update
 * scheduled on the BlueCherry web page is downloaded, installed and started
 * from inside blueCherryCheck().
 */

/**
 * Hand BlueCherry its handlers. Talks to the modem only, not to the network.
 * Call after WalterModem::begin() on every start.
 *
 * @return false when BlueCherry could not be initialised; the sign then runs
 * without update checks.
 */
bool blueCherrySetup();

/**
 * Contact BlueCherry if a check is due (once after start, then at the
 * configured interval). Blocks until the exchange has finished, which takes
 * seconds normally and many minutes when a firmware update is downloaded.
 * Restarts the sign when an update has been installed.
 *
 * @return true when a check ran and completed.
 */
bool blueCherryCheck();
