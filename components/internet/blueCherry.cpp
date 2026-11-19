#include "blueCherry.h"

#include <sdkconfig.h>

#if CONFIG_LINELINK_BLUECHERRY_ENABLE

#include <WalterBlueCherry.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static constexpr const char* TAG = "bluecherry";

static WalterBlueCherry bc;

static bool s_ready = false;
/** Running new firmware that has not been confirmed yet. */
static volatile bool s_confirmPending = false;
/** A downloaded update is waiting to be installed. */
static volatile bool s_installPending = false;
/** Time of the last check, 0 = none since start. */
static int64_t s_lastCheckUs = 0;

/**
 * Update events. Runs on the BlueCherry task (or inside init), so it only
 * sets flags; installing and restarting happen in blueCherryCheck().
 */
static bool otaHandler(BlueCherryOtaEvent event, const BlueCherryOtaInfo* info, void* args)
{
    (void) args;
    switch (event) {
    case BLUECHERRY_OTA_EVENT_DOWNLOAD_AVAILABLE:
        ESP_LOGI(TAG, "Firmware v%d available (%lu bytes), downloading", info->version,
                 static_cast<unsigned long>(info->size));
        bc.otaStartDownload();
        return true;

    case BLUECHERRY_OTA_EVENT_DOWNLOAD_STARTED:
        ESP_LOGI(TAG, "Downloading firmware v%d", info->version);
        break;

    case BLUECHERRY_OTA_EVENT_DOWNLOAD_PROGRESS:
        ESP_LOGI(TAG, "Download: %lu / %lu bytes", static_cast<unsigned long>(info->bytes_received),
                 static_cast<unsigned long>(info->size));
        break;

    case BLUECHERRY_OTA_EVENT_DOWNLOAD_COMPLETE:
        ESP_LOGI(TAG, "Firmware v%d downloaded", info->version);
        s_installPending = true;
        return true;

    case BLUECHERRY_OTA_EVENT_FIRSTBOOT:
        /* Not confirmed here: the new firmware first has to prove that it
         * can reach the network and BlueCherry, or a bad update could never
         * be replaced. Until then a restart returns to the old firmware. */
        ESP_LOGW(TAG, "First start of new firmware, confirming after a successful check-in");
        s_confirmPending = true;
        return true;

    case BLUECHERRY_OTA_EVENT_FAILED:
        ESP_LOGE(TAG, "Firmware v%d update failed, error %u", info->version, info->error_code);
        break;
    }
    return false;
}

static void installAndRestart()
{
    ESP_LOGW(TAG, "Installing the downloaded firmware and restarting");
    if (!bc.otaInstall()) {
        ESP_LOGE(TAG, "Could not install the firmware, keeping the current one");
        s_installPending = false;
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(500)); /* Let the log line out. */
    esp_restart();
}

bool blueCherrySetup()
{
    if (sizeof(CONFIG_LINELINK_BLUECHERRY_DEVICE_TYPE) <= 1) {
        ESP_LOGW(TAG, "No BlueCherry device type set (menuconfig, LineLink > BlueCherry); "
                      "a board that has no certificate yet cannot request one");
    }

    /* Before init: init itself reports a first start and a waiting download. */
    bc.setOtaHandler(otaHandler, NULL);

    const char* type = sizeof(CONFIG_LINELINK_BLUECHERRY_DEVICE_TYPE) > 1
                           ? CONFIG_LINELINK_BLUECHERRY_DEVICE_TYPE
                           : NULL;
    if (!bc.init(CONFIG_LINELINK_BLUECHERRY_TLS_PROFILE, type, NULL)) {
        ESP_LOGE(TAG, "Could not initialise BlueCherry, running without update checks");
        return false;
    }
    s_ready = true;
    ESP_LOGI(TAG, "BlueCherry ready");
    return true;
}

bool blueCherryCheck()
{
    if (!s_ready) {
        return false;
    }
    if (s_installPending) {
        installAndRestart();
    }

    int64_t now = esp_timer_get_time();
    int64_t interval = static_cast<int64_t>(CONFIG_LINELINK_BLUECHERRY_SYNC_MINUTES) * 60 * 1000000LL;
    if (s_lastCheckUs != 0 && now - s_lastCheckUs < interval) {
        return false;
    }
    s_lastCheckUs = now;

    ESP_LOGI(TAG, "Checking in with BlueCherry");
    if (!bc.sync()) {
        ESP_LOGW(TAG, "Could not start the BlueCherry check");
        return false;
    }

    /* IDLE means everything is settled, including a firmware download. */
    int64_t deadline = now + static_cast<int64_t>(CONFIG_LINELINK_BLUECHERRY_SYNC_TIMEOUT_MINUTES) *
                                 60 * 1000000LL;
    while (bc.getState() != BLUECHERRY_STATE_IDLE) {
        if (esp_timer_get_time() > deadline) {
            ESP_LOGW(TAG, "BlueCherry check did not finish in %d minutes, carrying on",
                     CONFIG_LINELINK_BLUECHERRY_SYNC_TIMEOUT_MINUTES);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGI(TAG, "BlueCherry check done");

    if (s_confirmPending) {
        /* The new firmware started, got on the network and reached BlueCherry. */
        if (bc.otaMarkValid()) {
            ESP_LOGI(TAG, "New firmware confirmed");
            s_confirmPending = false;
        } else {
            ESP_LOGE(TAG, "Could not confirm the new firmware");
        }
    }
    if (s_installPending) {
        installAndRestart();
    }
    return true;
}

#else /* !CONFIG_LINELINK_BLUECHERRY_ENABLE */

bool blueCherrySetup()
{
    return false;
}

bool blueCherryCheck()
{
    return false;
}

#endif
