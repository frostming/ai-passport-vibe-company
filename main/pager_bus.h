// main/pager_bus.h —— 工作任务 → 应用任务的事件投递接口（实现在 main.c）。
//
// 所有异步来源（按键回调、NimBLE host 与 pager_link 任务、音频任务）都只通过这里把事件放进应用
// 任务的 FreeRTOS 队列，由应用任务串行调用 pager_app_handle()。这样业务状态只有
// 一个写者，无需额外加锁。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "pager_app.h"

#ifdef __cplusplus
extern "C" {
#endif

// 单调毫秒时钟（esp_timer），约 49 天回绕；reducer 用无符号差值比较，回绕安全。
uint32_t pager_now_ms(void);

// 投递事件（按值复制）。timeout_ms=0 表示不等待（按键回调必须用 0）。
// 队列满时返回 false：调用方若投递的是 PAGER_EV_MSG，需自行释放 msg。
bool pager_post(const pager_event_t *ev, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
