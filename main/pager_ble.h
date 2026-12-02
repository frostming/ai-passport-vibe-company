// main/pager_ble.h —— BLE 传输（线协议 v2）：NimBLE 单连接 GATT peripheral。
// 权威规范：tools/alma_bridge/PROTOCOL.md。
//
// GATT：服务 a1a70001-5d8f-4c1e-9b7a-0a1a2a3a4a5a
//   RX a1a70002-…（Write + Write Without Response，需加密+认证）：Mac → 卡片字节流
//   TX a1a70003-…（Notify，CCCD 需加密+认证）：卡片 → Mac 字节流
// 安全：LE Secure Connections + MITM，IO 能力 DisplayOnly：首次访问时卡片显示 6 位配对码
//   （通过 PAGER_EV_LINK / PAGER_LINK_PAIRING 交给界面），用户在 Mac 弹窗中输入。绑定写入 NVS。
// 广播：名称 AlmaPager-XXXX（扫描响应）+ 128-bit 服务 UUID；断开后先快速广播 30 s
//   （20–30 ms），之后慢速（417.5–546.25 ms，Apple 推荐值）以省电。
//
// 任务模型：
//   NimBLE host 任务（BSP 外的 nimble_port 任务）：GAP/GATT 回调，只做状态记录与字节拷贝。
//     RX 写入 → s_rx 流缓冲（不阻塞）；链路状态 → pager_post(PAGER_EV_LINK)。
//   pager_link 任务（优先级 5，栈 6 KB）：从流缓冲重组 [type][len][payload] 帧并解码 JSON
//     投递给应用任务；TX 订阅后发送 hello，每 15 s ping，45 s 未收到任何字节则断开；
//     按 MTU−3 把发送环中的字节切片 notify，mbuf 不足时退避重试（拥塞控制）。
//   发送接口只把整帧写进发送环（互斥锁保护，帧不交错），从不等待空中发送完成，
//   因此按键回调与 LVGL 永远不会被 BLE 阻塞；音频任务可选择等待环中空间。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[20];   // 广播名 AlmaPager-XXXX（蓝牙 MAC 后两字节，大写十六进制）
    char addr[18];   // 蓝牙公共地址 AA:BB:CC:DD:EE:FF
    char dev[16];    // hello.dev：AP-XXXXXX（蓝牙 MAC 后三字节）
} pager_ble_ident_t;

// 读取蓝牙 MAC 并生成名称/地址/设备 id（不需要 BLE 已启动）。
esp_err_t pager_ble_ident(pager_ble_ident_t *out);

// 初始化控制器与 NimBLE host、注册 GATT 服务并开始广播。要求 NVS 已初始化
// （绑定持久化），应用任务已在消费事件队列。只能调用一次。
esp_err_t pager_ble_start(const pager_ble_ident_t *id, const char *fw);

// 发送一帧 JSON（自动加帧头）。只入队、不阻塞。未订阅返回 ESP_ERR_INVALID_STATE，
// 发送环已满返回 ESP_ERR_NO_MEM。线程安全。
esp_err_t pager_ble_send_json(const char *json, size_t len);

// 发送一帧音频（type 为 0x02 或 0x03）。发送环空间不足时最多等待 timeout_ms
// （音频任务用于节流）；为 JSON 预留 1 KB，音频不会把控制消息挤出去。线程安全。
esp_err_t pager_ble_send_audio(uint8_t type, const uint8_t *payload, size_t len,
                               uint32_t timeout_ms);

// 删除所有绑定（先断开当前连接），随后以“未配对”状态重新广播。非阻塞，线程安全。
void pager_ble_forget(void);

// true：录音推流用短连接间隔（15–30 ms，无从机延迟）；false：省电参数
// （60–90 ms，从机延迟 2）。未连接时只记录偏好，连接后生效。非阻塞，线程安全。
void pager_ble_set_fast(bool fast);

#ifdef __cplusplus
}
#endif
