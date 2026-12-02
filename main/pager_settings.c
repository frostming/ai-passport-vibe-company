// main/pager_settings.c —— NVS 持久化实现。详见 pager_settings.h。
#include "pager_settings.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "pager_set";
static const char *NS = "almapager";   // NVS 命名空间（≤15 字符）
static bool s_ready;                    // nvs_flash_init 成功后才访问 NVS

// v1（Wi-Fi 版）写入过的键。升级到 BLE 版后不再使用，启动时删除，避免 Wi-Fi 密码与
// 旧配对 token 留在 Flash 里。
static const char *const LEGACY_KEYS[] = { "ssid", "pass", "host", "port", "token", "portal" };

static esp_err_t open_ns(nvs_open_mode_t mode, nvs_handle_t *h)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    return nvs_open(NS, mode, h);
}

static void purge_legacy(void)
{
    nvs_handle_t h;
    if (open_ns(NVS_READWRITE, &h) != ESP_OK) return;
    bool changed = false;
    for (size_t i = 0; i < sizeof(LEGACY_KEYS) / sizeof(LEGACY_KEYS[0]); ++i) {
        if (nvs_erase_key(h, LEGACY_KEYS[i]) == ESP_OK) changed = true;
    }
    if (changed) {
        (void)nvs_commit(h);
        ESP_LOGI(TAG, "已清除 v1 Wi-Fi 配置与旧配对 token");
    }
    nvs_close(h);
}

esp_err_t pager_settings_init(void)
{
    if (s_ready) return ESP_OK;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        // 不自动擦除：分区异常应由用户决定是否完整重刷，避免静默丢失数据（含 BLE 绑定）。
        ESP_LOGE(TAG, "NVS 初始化失败: %s；本次运行不保存设置", esp_err_to_name(err));
        return err;
    }
    s_ready = true;
    purge_legacy();
    return ESP_OK;
}

uint8_t pager_settings_load_volume(uint8_t def)
{
    nvs_handle_t h;
    uint8_t v = def;
    if (open_ns(NVS_READONLY, &h) != ESP_OK) return def;
    if (nvs_get_u8(h, "volume", &v) != ESP_OK || v > 3) v = def;
    nvs_close(h);
    return v;
}

esp_err_t pager_settings_save_volume(uint8_t level)
{
    nvs_handle_t h;
    esp_err_t err = open_ns(NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "volume", level);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}
