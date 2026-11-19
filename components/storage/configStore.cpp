#include "configStore.h"

#include <esp_log.h>
#include <nvs.h>
#include <nvs_flash.h>

static constexpr const char* TAG = "config";
static constexpr const char* NVS_NAMESPACE = "linelink";
static constexpr const char* KEY_CONFIG = "cfg";
static constexpr const char* KEY_COMMAND = "cmd_id";

static bool s_ready = false;

bool storageInit()
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs to be erased (%s)", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    s_ready = (err == ESP_OK);
    if (!s_ready) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
    }
    return s_ready;
}

bool configLoad(SignConfig& cfg)
{
    cfg = SignConfig {};
    if (!s_ready) {
        return false;
    }

    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false; /* Namespace does not exist yet. */
    }

    SignConfig stored;
    size_t size = sizeof(stored);
    esp_err_t err = nvs_get_blob(handle, KEY_CONFIG, &stored, &size);
    nvs_close(handle);

    if (err != ESP_OK || size != sizeof(stored) || stored.layout != SIGN_CONFIG_LAYOUT) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "Stored configuration is not usable, using defaults");
        }
        return false;
    }

    sanitizeConfig(stored);
    cfg = stored;
    return true;
}

bool configSave(const SignConfig& cfg)
{
    if (!s_ready) {
        return false;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, KEY_CONFIG, &cfg, sizeof(cfg));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not save configuration: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

void configErase()
{
    if (!s_ready) {
        return;
    }

    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        esp_err_t err = nvs_erase_key(handle, KEY_CONFIG);
        if (err == ESP_OK) {
            nvs_commit(handle);
        }
        nvs_close(handle);
    }
}

uint32_t lastCommandIdLoad()
{
    uint32_t id = 0;
    if (!s_ready) {
        return id;
    }

    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        nvs_get_u32(handle, KEY_COMMAND, &id);
        nvs_close(handle);
    }
    return id;
}

void lastCommandIdSave(uint32_t id)
{
    if (!s_ready) {
        return;
    }

    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        if (nvs_set_u32(handle, KEY_COMMAND, id) == ESP_OK) {
            nvs_commit(handle);
        }
        nvs_close(handle);
    }
}
