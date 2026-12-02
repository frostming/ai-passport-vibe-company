// main/pager_app.h —— Alma 传呼机应用状态机（纯逻辑 reducer，可主机测试）。
//
// 设计：所有业务状态集中在 pager_app_t，只由应用任务（pager_app 任务）串行修改。
// 输入是事件（按键、网络消息、录音结果、时钟节拍），输出是动作列表（发送 JSON、
// 开始/停止录音、提示音、背光、持久化……）。本模块不调用任何 ESP-IDF / LVGL API：
// 副作用全部由 main.c 按动作执行，因此整个交互流程可以在主机上逐键测试。
//
// 屏幕与按键（UP / DOWN / OK；“长按”= 按住约 0.5 s）：
//   首页 HOME       ▲▼ 选择条目    OK 打开    长按OK 菜单
//   审批 APPROVAL   OK 允许一次（需再按 OK 确认）  ▼ 拒绝   ▲ 滚动详情   长按▼ 返回
//   提问 QUESTION   ▲▼ 选择行      OK 选定/切换   长按OK 语音回答（允许自定义时）  长按▼ 返回
//   完成 DONE       OK 已读        长按OK 语音回复   ▲▼ 滚动   长按▼ 返回
//   录音 VOICE      松开OK 结束    ▼ 取消
//   识别结果        OK 发送/使用   ▼ 取消    长按OK 重录
//   菜单 MENU       ▲▼ 选择        OK 执行    长按▼ 返回
//   配对 PAIR       （显示 BLE 配对码，配对完成/失败自动离开）长按OK 菜单
// 屏幕熄灭时，第一次按键只负责唤醒，整次按压（含随后的单击/长按/抬起）都被吞掉。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pager_proto.h"
#include "pager_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- 时间参数（ms）----
#define PAGER_DIM_AFTER_MS        30000   // 无操作 30 s 后调暗背光
#define PAGER_OFF_AFTER_MS        120000  // 无操作 2 min 后关闭背光
#define PAGER_CONFIRM_GUARD_MS    600     // 确认浮层打开后忽略 OK 的时间，防止连按误确认
#define PAGER_CONFIRM_TIMEOUT_MS  8000    // 确认浮层无操作自动取消
#define PAGER_RESULT_TIMEOUT_MS   15000   // 发送决定后等待 result 的时间，超时解锁可重试
#define PAGER_ASR_TIMEOUT_MS      20000   // 等待识别结果的时间
#define PAGER_VOICE_MAX_MS        30000   // 单次录音上限（协议约定）
#define PAGER_VOICE_MIN_MS        400     // 短于此视为误触，取消
#define PAGER_TOAST_MS            2200    // 底部提示显示时长
#define PAGER_SWALLOW_MAX_MS      2500    // 唤醒按键吞键保护的兜底时长

// 背光档位（百分比）
#define PAGER_BL_FULL             90
#define PAGER_BL_DIM              12
#define PAGER_BL_OFF              0

#define PAGER_HISTORY_LEN         4       // 首页“最近”记录条数
#define PAGER_VOLUME_LEVELS       4       // 静音/低/中/高
#define PAGER_TX_JSON_MAX         700     // 单条外发 JSON 上限（answer 最长约 300 字节）
#define PAGER_MAX_ACTIONS         6

// ---- 输入 ----
typedef enum { PAGER_KEY_UP = 0, PAGER_KEY_DOWN, PAGER_KEY_OK } pager_key_t;
typedef enum {
    PAGER_KEV_PRESS = 0,   // 按下
    PAGER_KEV_CLICK,       // 单击（抬起后约 180 ms 判定）
    PAGER_KEV_DOUBLE,      // 双击（不会再产生 CLICK）
    PAGER_KEV_LONG,        // 长按开始（按住约 500 ms）
    PAGER_KEV_RELEASE,     // 抬起
} pager_key_event_t;

// BLE 链路阶段（由 pager_ble 上报；ONLINE 由 reducer 在收到 welcome 时自行设置）。
typedef enum {
    PAGER_LINK_OFF = 0,        // 蓝牙尚未就绪（启动中或初始化失败）
    PAGER_LINK_ADVERTISING,    // 广播中，等待 Mac 连接（bonded 区分“未配对/等待连接”）
    PAGER_LINK_PAIRING,        // 已连接，正在 LE Secure Connections 配对，passkey 有效
    PAGER_LINK_CONNECTED,      // 已连接（已加密或等待加密/订阅），hello 后等待 welcome
    PAGER_LINK_ONLINE,         // 已收到 welcome
} pager_link_t;

typedef struct {
    pager_link_t link;
    bool bonded;              // NVS 中至少有一个 BLE 绑定
    uint32_t passkey;         // PAIRING 时显示的 6 位配对码
} pager_link_info_t;

// 录音任务上报的结束原因。
typedef enum {
    PAGER_REC_ENDED = 0,      // 正常结束（用户松开或达到上限）
    PAGER_REC_CANCELLED,      // 用户取消
    PAGER_REC_FAILED,         // I2S 或网络错误
} pager_rec_result_t;

typedef enum {
    PAGER_EV_KEY = 0,
    PAGER_EV_TICK,            // 周期节拍（约 100 ms），驱动超时与背光
    PAGER_EV_LINK,            // 链路状态变化
    PAGER_EV_MSG,             // 桥接消息（msg 所有权转移给 reducer）
    PAGER_EV_REC_DONE,        // 录音结束（音频任务已发完最后一帧）
    PAGER_EV_REC_LEVEL,       // 录音音量（0..100），仅用于界面
    PAGER_EV_BATTERY,         // 电量（-1 不可用）
} pager_event_type_t;

typedef struct {
    pager_event_type_t type;
    uint32_t now_ms;          // 事件时刻（单调毫秒）
    union {
        struct { pager_key_t key; pager_key_event_t ev; } key;
        pager_link_info_t link;
        pager_msg_t *msg;     // 堆分配；reducer 负责释放（含其中的 item）
        struct { uint32_t seq; pager_rec_result_t result; uint32_t duration_ms; } rec;
        int level;
        int battery;
    } u;
} pager_event_t;

// ---- 输出 ----
typedef enum {
    PAGER_ACT_SEND_JSON = 0,  // 发送 json（JSON 帧）
    PAGER_ACT_REC_START,      // 开始录音并推流，arg = seq（voice_begin 已先行发送）
    PAGER_ACT_REC_STOP,       // 停止录音（正常结束），arg = seq
    PAGER_ACT_REC_CANCEL,     // 停止录音（取消，丢弃剩余音频），arg = seq
    PAGER_ACT_CHIME,          // 提示音，arg = pager_chime_t
    PAGER_ACT_BACKLIGHT,      // 设置背光，arg = 百分比
    PAGER_ACT_FORGET_PAIRING, // 断开连接并删除所有 BLE 绑定，随后重新广播（未配对）
    PAGER_ACT_SAVE_VOLUME,    // 保存音量档位，arg = 0..3
    PAGER_ACT_LINK_FAST,      // arg=1：录音推流用短连接间隔；arg=0：恢复省电连接参数
} pager_action_type_t;

typedef enum {
    PAGER_CHIME_ALERT = 0,    // 审批/提问：两声上行
    PAGER_CHIME_DONE,         // 完成：一声
    PAGER_CHIME_ERROR,        // 错误：两声下行
    PAGER_CHIME_SENT,         // 已发送：短促一声
} pager_chime_t;

typedef struct {
    pager_action_type_t type;
    int32_t arg;
    char text[PAGER_TX_JSON_MAX];   // SEND_JSON 的 JSON
} pager_action_t;

typedef struct {
    pager_action_t list[PAGER_MAX_ACTIONS];
    uint8_t count;
    bool render;              // 界面需要重绘
} pager_actions_t;

// ---- 状态 ----
typedef enum {
    PAGER_SCR_HOME = 0,
    PAGER_SCR_PAIR,
    PAGER_SCR_ITEM,           // 当前条目（审批/提问/完成），由 view_uid 指定
    PAGER_SCR_VOICE,          // 录音/识别/确认
    PAGER_SCR_MENU,
} pager_screen_t;

typedef enum {
    PAGER_OV_NONE = 0,
    PAGER_OV_CONFIRM_ALLOW,   // “允许一次？”
    PAGER_OV_CONFIRM_SUBMIT,  // “提交答案？”
    PAGER_OV_CONFIRM_FORGET,  // “忘记配对？”
    PAGER_OV_INFO,            // 设备信息
} pager_overlay_t;

typedef enum {
    PAGER_VOICE_IDLE = 0,
    PAGER_VOICE_RECORDING,
    PAGER_VOICE_STOPPING,     // 已请求停止，等待音频任务发完最后一帧
    PAGER_VOICE_WAIT_ASR,
    PAGER_VOICE_REVIEW,       // 显示识别文本，等待确认
    PAGER_VOICE_COMMITTING,   // 已发送 voice_commit，等待 result
    PAGER_VOICE_ERROR,
} pager_voice_phase_t;

typedef enum {
    PAGER_MENU_VOLUME = 0,
    PAGER_MENU_FORGET,
    PAGER_MENU_INFO,
    PAGER_MENU_BACK,
    PAGER_MENU_COUNT,
} pager_menu_row_t;

typedef struct {
    char text[PAGER_BYTES(PAGER_TITLE_CP) + 24];
    bool ok;                  // 绿色对勾或红色叉
} pager_history_t;

typedef struct {
    // ---- 静态信息 ----
    char device_id[16];       // AP-XXXXXX（hello.dev，取自蓝牙 MAC 后三字节）
    char fw[24];
    char ble_name[20];        // 广播名 AlmaPager-XXXX
    char ble_addr[18];        // 蓝牙地址 AA:BB:CC:DD:EE:FF

    // ---- 连接 ----
    pager_link_info_t link;
    bool alma;                // 桥接报告 Alma 是否在运行
    int running;              // 运行中的会话数
    int pending;              // Mac 端待处理数
    char mac_name[PAGER_BYTES(PAGER_NAME_CP)];
    int battery;              // 电量 %，-1 不可用

    // ---- 界面 ----
    pager_screen_t screen;
    pager_overlay_t overlay;
    uint32_t overlay_at_ms;
    uint8_t home_sel;         // 首页选中条目下标
    uint32_t view_uid;        // ITEM/VOICE 关联的条目
    uint8_t cursor;           // 提问页行光标 / 菜单光标
    int16_t scroll;           // 详情滚动步数（界面按步数换算像素）
    char toast[96];
    bool toast_ok;
    uint32_t toast_until_ms;

    // ---- 队列与历史 ----
    pager_queue_t queue;
    pager_history_t history[PAGER_HISTORY_LEN];   // [0] 最新
    uint8_t history_count;

    // ---- 语音 ----
    pager_voice_phase_t voice;
    bool voice_thread_ctx;    // true：回复会话；false：回答提问
    uint32_t voice_seq;       // 当前录音 seq（单调递增，起点随机，跨重启不易重复）
    uint32_t voice_next_seq;
    uint32_t voice_at_ms;     // 当前阶段开始时刻
    uint8_t voice_q;          // 回答提问时对应的问题下标
    int voice_level;          // 0..100
    char voice_text[PAGER_BYTES(PAGER_ASR_CP)];   // 识别文本或错误信息
    char voice_target[PAGER_ID_MAX];               // 请求 id 或 thread id

    // ---- 设置与电源 ----
    uint8_t volume;           // 0..3
    uint8_t backlight;        // 当前背光百分比
    uint32_t last_activity_ms;
    int8_t swallow_key;       // ≥0：正在吞掉的唤醒按键
    bool swallow_long;        // 被吞的按键已触发长按，需等到抬起
    uint32_t swallow_until_ms;
    uint32_t now_ms;
} pager_app_t;

// 初始化。seq_seed 为首个语音 seq（0 视为 1）；桥接按 dev+seq 保存最近 64 段转写，
// 重启后 seq 不应从 1 重新开始，调用方传入随机数。
void pager_app_init(pager_app_t *app, const char *device_id, const char *fw,
                    const char *ble_name, const char *ble_addr, uint8_t volume,
                    uint32_t seq_seed, uint32_t now_ms);

// 是否已配对（NVS 中有 BLE 绑定），供界面使用。
bool pager_app_paired(const pager_app_t *app);

// 处理一个事件并输出动作。out 由调用方提供（建议静态分配，约 4 KB）。
// 线程：只能在应用任务中调用。
void pager_app_handle(pager_app_t *app, const pager_event_t *ev, pager_actions_t *out);

// 释放队列等动态资源。
void pager_app_deinit(pager_app_t *app);

// ---- 供界面读取的派生信息（纯函数）----
// 当前查看的条目（可能为 NULL）。
pager_item_t *pager_app_view_item(const pager_app_t *app);
// 当前条目在队列中的序号（从 1 开始），用于“1/3”；不在队列返回 0。
unsigned pager_app_view_pos(const pager_app_t *app);
// 提问页当前问题的行数与每行含义。
typedef enum {
    PAGER_ROW_OPTION = 0,     // 选项（index 为选项下标）
    PAGER_ROW_VOICE,          // 语音回答
    PAGER_ROW_NEXT,           // 下一题 / 提交（多选题）
    PAGER_ROW_DECLINE,        // 拒绝回答
} pager_row_kind_t;
typedef struct { pager_row_kind_t kind; uint8_t index; } pager_row_t;
unsigned pager_app_question_rows(const pager_item_t *item, unsigned q, pager_row_t *rows,
                                 unsigned max_rows);
// 音量档位对应的输出百分比。
uint8_t pager_volume_percent(uint8_t level);
// 音量档位名称。
const char *pager_volume_name(uint8_t level);

#ifdef __cplusplus
}
#endif
