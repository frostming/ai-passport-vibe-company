// main/pager_settings.h —— Alma 传呼机持久化设置（NVS 命名空间 "almapager"）。
//
// 键：volume（0..3）。BLE 绑定（LTK/IRK）由 NimBLE 自己存放在 NVS（CONFIG_BT_NIMBLE_NVS_PERSIST），
// 不在本命名空间内；“忘记配对”通过 pager_ble_forget() 清除。
// 线程：所有函数都会访问 Flash，可能阻塞数毫秒到数十毫秒；只在启动流程或应用任务中调用，
// 不得在按键回调或 LVGL 任务中调用。各写入函数自带 commit。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 初始化 NVS 分区（nvs_flash_init），并删除 v1 遗留的 Wi-Fi/token 键。必须在 BLE 启动前调用
// （NimBLE 绑定存储依赖 NVS）。失败时不擦除分区，返回错误，调用方以“无持久化”模式继续。
esp_err_t pager_settings_init(void);

uint8_t pager_settings_load_volume(uint8_t def);
esp_err_t pager_settings_save_volume(uint8_t level);

#ifdef __cplusplus
}
#endif
