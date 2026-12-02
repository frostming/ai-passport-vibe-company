// main/pager_proto.h —— Alma 传呼机与 Mac 桥接之间的线协议 v2（纯逻辑，可主机测试）。
// 权威规范：tools/alma_bridge/PROTOCOL.md（中文版 PROTOCOL.zh_CN.md）。
//
// 传输：BLE GATT（卡片 RX/TX 特征各承载一条连续字节流，见 pager_ble.h）。
// 帧格式：[type u8][len u16 大端][payload]。
//   0x01 = JSON UTF-8 对象（len ≤ 4096，双向）；
//   0x02 = 音频 PCM16LE 16 kHz 单声道，仅设备→桥接（len ≤ 2048）；
//   0x03 = IMA ADPCM 16 kHz 单声道，仅设备→桥接（len ≤ 2048，见 pager_adpcm.h）。
// 未知类型：跳过 payload 忽略；已知类型超长：调用方必须断开链路。
//
// 本模块提供：
// 1. 流式帧解码器（任意切分的 GATT 写入都能正确拼帧，不需要整帧缓冲非 JSON 帧）；
// 2. 桥接→设备 JSON 消息解码为有界结构体（含字符串清洗/截断、字段缺失防御）；
// 3. 设备→桥接 JSON 构造（带转义），所有输出都写入调用方缓冲，不分配内存。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// 常量（与桥接端约定，修改需同步桥接实现）
// ---------------------------------------------------------------------------
#define PAGER_PROTO_VERSION    2
#define PAGER_FRAME_JSON       0x01
#define PAGER_FRAME_AUDIO      0x02
#define PAGER_FRAME_ADPCM      0x03
#define PAGER_FRAME_HDR_LEN    3
#define PAGER_JSON_MAX         4096   // JSON payload 上限（字节）
#define PAGER_AUDIO_MAX        2048   // PCM 音频 payload 上限（字节）= 1024 个样本 = 64 ms
#define PAGER_ADPCM_MAX        2048   // ADPCM payload 上限（字节）= 4 字节头 + 4088 个样本

// 桥接承诺的码点上限；设备端再按这些上限截断一次（防御）。
#define PAGER_TITLE_CP         32
#define PAGER_DETAIL_CP        200
#define PAGER_QUESTION_CP      160
#define PAGER_HEADER_CP        32
#define PAGER_LABEL_CP         32
#define PAGER_DONE_TEXT_CP     160
#define PAGER_ASR_CP           200
#define PAGER_TOOL_CP          40
#define PAGER_NAME_CP          32
#define PAGER_ERR_CP           60

// 字节缓冲：每码点最多 4 字节 + NUL。
#define PAGER_BYTES(cp)        ((cp) * 4 + 1)

#define PAGER_ID_MAX           64     // requestId / threadId 最大 63 字节；超长消息丢弃（不能截断回显）
#define PAGER_MAX_QUESTIONS    4
#define PAGER_MAX_OPTIONS      6
#define PAGER_PASSKEY_LEN      6      // BLE 配对码位数（卡片显示）

// ---------------------------------------------------------------------------
// 流式帧解码
// ---------------------------------------------------------------------------
typedef enum {
    PF_NEED_MORE = 0,   // 输入已耗尽，尚无完整 JSON 帧
    PF_JSON,            // rx->buf[0..rx->payload_len) 是一帧完整 JSON（已 NUL 结尾）
    PF_OVERSIZE,        // 帧长度超过上限：调用方必须断开重连，并 reset 解码器
} pager_frame_result_t;

typedef struct {
    uint8_t hdr[PAGER_FRAME_HDR_LEN];
    uint8_t hdr_got;        // 已收集的头字节数（0..3）
    uint8_t type;           // 当前帧类型
    uint16_t payload_len;   // 当前帧 payload 长度
    uint16_t payload_got;   // 已接收（或已跳过）的 payload 字节
    bool in_payload;        // 正在接收 payload
    uint32_t skipped_frames;// 被忽略的未知/方向错误帧计数（诊断用）
    char buf[PAGER_JSON_MAX + 1];  // JSON 帧缓冲（+1 存放 NUL）
} pager_frame_rx_t;

void pager_frame_rx_reset(pager_frame_rx_t *rx);

// 消费 data[0..len) 中的字节，直到凑满一帧 JSON、发现超长帧或输入耗尽。
// *consumed 返回本次实际消费的字节数；返回 PF_JSON 时调用方处理完 rx->buf 后，
// 应以 data+consumed 继续调用，处理剩余字节。
// 0x02/0x03（音频）帧在设备方向上无意义：长度合法时跳过，超长时同样判为 PF_OVERSIZE。
pager_frame_result_t pager_frame_feed(pager_frame_rx_t *rx, const uint8_t *data, size_t len,
                                      size_t *consumed);

// 写出 3 字节帧头。len 超过该类型上限时返回 false。
bool pager_frame_header(uint8_t type, size_t len, uint8_t out[PAGER_FRAME_HDR_LEN]);

// ---------------------------------------------------------------------------
// 业务条目（审批 / 提问 / 完成通知）
// ---------------------------------------------------------------------------
typedef enum {
    PAGER_ITEM_APPROVAL = 0,
    PAGER_ITEM_QUESTION,
    PAGER_ITEM_DONE,
} pager_item_kind_t;

typedef struct {
    char header[PAGER_BYTES(PAGER_HEADER_CP)];      // 问题小标题（可为空）
    char *text;                                     // 问题正文（malloc，非 NULL）
    char *opts[PAGER_MAX_OPTIONS];                  // 选项标签（malloc，前 n_opts 个非 NULL）
    uint8_t n_opts;
    bool multi;                                     // 多选
    bool custom;                                    // 允许自定义（语音）回答
} pager_question_t;

// 用户在设备上对单个问题的回答进度。
typedef struct {
    uint8_t sel_mask;     // 选中选项位图（bit i = opts[i]）
    uint32_t voice_seq;   // 非 0：该题以语音回答，值为 voice seq
    bool answered;
} pager_answer_t;

// 一条待显示的条目。由协议解码分配，由队列持有，pager_item_free 释放。
typedef struct pager_item {
    pager_item_kind_t kind;
    uint32_t uid;                               // 设备本地唯一编号（入队时分配）
    char id[PAGER_ID_MAX];                      // requestId（DONE 为空）
    char thread[PAGER_ID_MAX];                  // threadId（可为空）
    char title[PAGER_BYTES(PAGER_TITLE_CP)];    // 会话标题
    char tool[PAGER_BYTES(PAGER_TOOL_CP)];      // 工具名（仅审批）
    char *body;                                 // 审批 detail 或完成摘要 text（malloc，非 NULL）
    bool err;                                   // 完成通知是否为错误
    uint8_t n_questions;
    pager_question_t questions[PAGER_MAX_QUESTIONS];
    // ---- 设备端交互状态（不来自网络）----
    pager_answer_t answers[PAGER_MAX_QUESTIONS];
    uint8_t q_index;          // 当前作答的问题
    bool locked;              // 已发送决定，等待 result/gone，期间不可再次决定
    uint32_t locked_at_ms;    // 发送时刻，用于超时解锁
    uint8_t decision;         // 已发送的决定（pager_decision_t），用于结果提示文案
} pager_item_t;

// 设备已发送的决定类型。
typedef enum {
    PAGER_DECISION_NONE = 0,
    PAGER_DECISION_ALLOW,
    PAGER_DECISION_DENY,
    PAGER_DECISION_ANSWER,
    PAGER_DECISION_DECLINE,
} pager_decision_t;

void pager_item_free(pager_item_t *item);

// ---------------------------------------------------------------------------
// 桥接 → 设备消息
// ---------------------------------------------------------------------------
typedef enum {
    PM_INVALID = 0,   // JSON 非法、缺少必需字段等：忽略
    PM_UNKNOWN,       // 合法 JSON 但 t 未知：忽略（前向兼容）
    PM_WELCOME,
    PM_STATUS,
    PM_APPROVAL,
    PM_QUESTION,
    PM_DONE,
    PM_GONE,
    PM_ASR,
    PM_RESULT,
    PM_PONG,
} pager_msg_type_t;

typedef struct {
    pager_msg_type_t type;
    // welcome
    char name[PAGER_BYTES(PAGER_NAME_CP)];
    // status
    int running;
    int pending;
    bool alma;
    // approval / question / done：解码出的条目，所有权转移给接收者
    pager_item_t *item;
    // gone / result
    char id[PAGER_ID_MAX];   // gone 的 id，或 result 的 ref
    // asr / result
    uint32_t seq;
    bool ok;
    char text[PAGER_BYTES(PAGER_ASR_CP)];  // asr 识别文本，或 asr/result 的 err
} pager_msg_t;

// 解码一帧 JSON。json 不必 NUL 结尾。成功返回 true 且 out->type 不为 PM_INVALID。
// 审批/提问/完成会 malloc 一个 pager_item_t 放入 out->item；内存不足时返回 false
// （类型置 PM_INVALID，不泄漏）。调用方负责 pager_msg_release(out)。
// 线程：可重入；栈上使用约 3 KB（token 数组），调用任务的栈需预留。
bool pager_msg_decode(const char *json, size_t len, pager_msg_t *out);

// 释放 out->item（若仍持有）。
void pager_msg_release(pager_msg_t *msg);

// ---------------------------------------------------------------------------
// 设备 → 桥接 JSON 构造。成功返回写入长度（不含 NUL），缓冲不足返回 0。
// ---------------------------------------------------------------------------
// {"t":"hello","v":2,"dev":…,"fw":…}
size_t pager_build_hello(char *out, size_t size, const char *dev, const char *fw);
size_t pager_build_ping(char *out, size_t size);
// allow=true → "allow_once"，否则 "deny"
size_t pager_build_approve(char *out, size_t size, const char *id, bool allow);
size_t pager_build_answer(char *out, size_t size, const pager_item_t *item);
size_t pager_build_decline(char *out, size_t size, const char *id);
// thread_ctx=true → ctx "thread"，否则 "answer"
size_t pager_build_voice_begin(char *out, size_t size, uint32_t seq, bool thread_ctx,
                               const char *id);
size_t pager_build_voice_end(char *out, size_t size, uint32_t seq);
size_t pager_build_voice_cancel(char *out, size_t size, uint32_t seq);
size_t pager_build_voice_commit(char *out, size_t size, uint32_t seq);
size_t pager_build_dismiss(char *out, size_t size, const char *id);

#ifdef __cplusplus
}
#endif
