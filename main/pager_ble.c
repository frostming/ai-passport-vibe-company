// main/pager_ble.c —— BLE 传输实现（NimBLE peripheral）。详见 pager_ble.h。
#include "pager_ble.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_npl.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "pager_bus.h"
#include "pager_proto.h"
#include "pager_ring.h"

// ESP-IDF 的 NimBLE 示例使用这个存储初始化函数，但公共头文件没有声明它。
void ble_store_config_init(void);

static const char *TAG = "pager_ble";

// ---- 参数 ----
#define LINK_TASK_STACK      6144     // pager_msg_decode 约 3 KB 栈
#define LINK_TASK_PRIO       5
#define RX_STREAM_SIZE       6144     // Mac → 卡片待解析字节（一次重放的状态 + 若干条目）
#define TX_RING_SIZE         8192     // 卡片 → Mac 待发送字节（约 1 s ADPCM 音频）
#define TX_JSON_RESERVE      1024     // 音频不得占用的最后 1 KB，留给 voice_end 等控制消息
#define TX_MBUF_LOW_WATER    6        // 空闲 mbuf 少于此值时暂停 notify，给 RX 留缓冲
#define TX_RETRY_MS          8        // 拥塞时的重试间隔
#define PING_PERIOD_MS       15000    // 协议：每 15 s ping
#define RX_SILENCE_MS        45000    // 协议：45 s 没收到任何字节则断开
#define IDLE_WAIT_MS         250

// 广播间隔（0.625 ms 单位）。快速：20–30 ms，持续 30 s；慢速：417.5–546.25 ms。
#define ADV_FAST_MIN         32
#define ADV_FAST_MAX         48
#define ADV_FAST_MS          30000
#define ADV_SLOW_MIN         668
#define ADV_SLOW_MAX         874

// 连接参数（1.25 ms 单位；超时 10 ms 单位），满足 Apple Accessory Design Guidelines：
// max ≥ min + 15 ms，max × (latency + 1) ≤ 2 s，且 × 3 < 监督超时。
static const struct ble_gap_upd_params CONN_IDLE = {
    .itvl_min = 48, .itvl_max = 72, .latency = 2, .supervision_timeout = 500,   // 60–90 ms
};
static const struct ble_gap_upd_params CONN_FAST = {
    .itvl_min = 12, .itvl_max = 24, .latency = 0, .supervision_timeout = 500,   // 15–30 ms
};

// 128-bit UUID（小端字节序）：a1a7000X-5d8f-4c1e-9b7a-0a1a2a3a4a5a
#define PAGER_UUID(x)                                                                         \
    BLE_UUID128_INIT(0x5a, 0x4a, 0x3a, 0x2a, 0x1a, 0x0a, 0x7a, 0x9b, 0x1e, 0x4c, 0x8f, 0x5d, \
                     (x), 0x00, 0xa7, 0xa1)
static const ble_uuid128_t SVC_UUID = PAGER_UUID(0x01);
static const ble_uuid128_t RX_UUID = PAGER_UUID(0x02);
static const ble_uuid128_t TX_UUID = PAGER_UUID(0x03);

// 控制请求（由任意任务置位，在 host 任务中执行）。
#define CTL_FORGET     (1u << 0)
#define CTL_TERMINATE  (1u << 1)
#define CTL_PARAMS     (1u << 2)

// ---- 共享状态（s_lock 保护）----
static SemaphoreHandle_t s_lock;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint32_t s_gen;              // 每次新连接 +1
static bool s_subscribed;           // TX 通知已开启（已加密，可以通信）
static uint16_t s_mtu = 23;
static bool s_fast;                 // 期望的连接参数档位
static bool s_forget_pending;
static uint32_t s_ctl;
static bool s_rx_overflow;
static pager_ring_t s_tx;
static uint8_t s_tx_buf[TX_RING_SIZE];

static StreamBufferHandle_t s_rx;
static TaskHandle_t s_link_task;
static uint16_t s_tx_handle;
static uint8_t s_own_addr_type;
static struct ble_npl_event s_ctl_ev;
static pager_ble_ident_t s_id;
static char s_fw[24];
static pager_frame_rx_t s_frame;    // 4 KB+：只由 pager_link 任务使用
static uint8_t s_chunk[256];        // TX 切片（MTU ≤ 247）

static void reset_conn_locked(uint16_t conn_handle)
{
    if (s_conn == conn_handle) return;
    s_conn = conn_handle;
    s_gen++;
    s_subscribed = false;
    s_mtu = 23;
    s_rx_overflow = false;
    pager_ring_clear(&s_tx);
}

static int gap_event(struct ble_gap_event *event, void *arg);
static void start_advertising(bool fast);

// ===========================================================================
// 小工具
// ===========================================================================
static bool has_bonds(void)
{
    int n = 0;
    return ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &n) == 0 && n > 0;
}

static void post_link(pager_link_t link, uint32_t passkey)
{
    pager_event_t ev = { .type = PAGER_EV_LINK, .now_ms = pager_now_ms() };
    ev.u.link.link = link;
    ev.u.link.bonded = has_bonds();
    ev.u.link.passkey = passkey;
    if (!pager_post(&ev, 50)) ESP_LOGW(TAG, "链路事件丢失（队列满）");
}

static void wake_link_task(void)
{
    if (s_link_task) xTaskNotifyGive(s_link_task);
}

static void request_ctl(uint32_t bits)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ctl |= bits;
    xSemaphoreGive(s_lock);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_ctl_ev);
}

// ===========================================================================
// GATT
// ===========================================================================
static int chr_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt,
                      void *arg)
{
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    bool ours;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ours = conn_handle == s_conn;
    xSemaphoreGive(s_lock);
    if (!ours) return BLE_ATT_ERR_UNLIKELY;
    // 字节流：逐个 mbuf 拷进流缓冲，不在 host 任务里解析。满了说明 pager_link 任务严重
    // 落后，流已不完整，只能断开重来（协议规定断链丢弃半帧）。
    for (const struct os_mbuf *m = ctxt->om; m != NULL; m = SLIST_NEXT(m, om_next)) {
        if (m->om_len == 0) continue;
        if (xStreamBufferSend(s_rx, m->om_data, m->om_len, 0) != m->om_len) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_rx_overflow = true;
            xSemaphoreGive(s_lock);
            break;
        }
    }
    wake_link_task();
    return 0;
}

static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &RX_UUID.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP |
                         BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
            },
            {
                .uuid = &TX_UUID.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC |
                         BLE_GATT_CHR_F_NOTIFY_INDICATE_AUTHEN,
                .val_handle = &s_tx_handle,
            },
            { 0 },
        },
    },
    { 0 },
};

// ===========================================================================
// 广播与控制请求（host 任务）
// ===========================================================================
static void start_advertising(bool fast)
{
    struct ble_hs_adv_fields f = { 0 };
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = &SVC_UUID;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&f);
    if (rc != 0) {
        ESP_LOGE(TAG, "设置广播数据失败: %d", rc);
        return;
    }
    // 名称放在扫描响应：flags(3) + 128-bit UUID(18) + 名称(16) 超过 31 字节。
    struct ble_hs_adv_fields rsp = { 0 };
    rsp.name = (const uint8_t *)s_id.name;
    rsp.name_len = (uint8_t)strlen(s_id.name);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "设置扫描响应失败: %d", rc);
        return;
    }
    struct ble_gap_adv_params p = { 0 };
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    p.itvl_min = fast ? ADV_FAST_MIN : ADV_SLOW_MIN;
    p.itvl_max = fast ? ADV_FAST_MAX : ADV_SLOW_MAX;
    rc = ble_gap_adv_start(s_own_addr_type, NULL, fast ? ADV_FAST_MS : BLE_HS_FOREVER, &p,
                           gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "开始广播失败: %d", rc);
    }
}

static void apply_params(uint16_t conn, bool fast)
{
    int rc = ble_gap_update_params(conn, fast ? &CONN_FAST : &CONN_IDLE);
    if (rc != 0 && rc != BLE_HS_EALREADY) ESP_LOGW(TAG, "请求连接参数失败: %d", rc);
}

static void ctl_event(struct ble_npl_event *ev)
{
    (void)ev;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t ctl = s_ctl;
    s_ctl = 0;
    uint16_t conn = s_conn;
    bool fast = s_fast;
    if (ctl & CTL_FORGET) s_forget_pending = true;
    xSemaphoreGive(s_lock);

    if ((ctl & (CTL_FORGET | CTL_TERMINATE)) && conn != BLE_HS_CONN_HANDLE_NONE) {
        // 断开后在 DISCONNECT 事件里完成删除绑定与重新广播。
        int rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0) ESP_LOGW(TAG, "断开失败: %d", rc);
        return;
    }
    if (ctl & CTL_FORGET) {
        (void)ble_gap_adv_stop();
        int rc = ble_store_clear();
        ESP_LOGI(TAG, "已删除全部绑定 (rc=%d)", rc);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_forget_pending = false;
        xSemaphoreGive(s_lock);
        start_advertising(true);
        post_link(PAGER_LINK_ADVERTISING, 0);
    }
    if ((ctl & CTL_PARAMS) && conn != BLE_HS_CONN_HANDLE_NONE) apply_params(conn, fast);
}

// ===========================================================================
// GAP 事件（host 任务）
// ===========================================================================
static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "连接失败: %d", event->connect.status);
            start_advertising(true);
            return 0;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        // 对已绑定设备重连时，NimBLE 可能在 BLE_GAP_EVENT_CONNECT 之前就回调
        // ENC_CHANGE / SUBSCRIBE（恢复持久化的 CCCD）。若 s_conn 已由前者登记，
        // 不要清掉已经置位的 s_subscribed。
        reset_conn_locked(event->connect.conn_handle);
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "Mac 已连接 (handle=%u)", event->connect.conn_handle);
        // 数据长度扩展：一个 251 字节 LL 包装下一次 MTU 247 的通知。
        (void)ble_gap_set_data_len(event->connect.conn_handle, 251, 2120);
        post_link(PAGER_LINK_CONNECTED, 0);
        wake_link_task();
        return 0;

    case BLE_GAP_EVENT_DISCONNECT: {
        bool forget;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        s_subscribed = false;
        pager_ring_clear(&s_tx);
        forget = s_forget_pending;
        s_forget_pending = false;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "连接断开 (reason=0x%x)", event->disconnect.reason);
        if (forget) {
            int rc = ble_store_clear();
            ESP_LOGI(TAG, "已删除全部绑定 (rc=%d)", rc);
        }
        start_advertising(true);
        post_link(PAGER_LINK_ADVERTISING, 0);
        wake_link_task();
        return 0;
    }

    case BLE_GAP_EVENT_ADV_COMPLETE: {
        // 快速广播 30 s 到期：没有连接则转入慢速广播。
        bool idle;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        idle = s_conn == BLE_HS_CONN_HANDLE_NONE;
        xSemaphoreGive(s_lock);
        if (idle) start_advertising(false);
        return 0;
    }

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io io = { .action = BLE_SM_IOACT_DISP };
            io.passkey = esp_random() % 1000000u;
            ESP_LOGI(TAG, "配对请求，显示配对码");   // 不把配对码写进日志
            post_link(PAGER_LINK_PAIRING, io.passkey);
            return ble_sm_inject_io(event->passkey.conn_handle, &io);
        }
        return BLE_HS_ENOTSUP;

    case BLE_GAP_EVENT_ENC_CHANGE: {
        struct ble_gap_conn_desc d;
        if (event->enc_change.status == 0 &&
            ble_gap_conn_find(event->enc_change.conn_handle, &d) == 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_conn == BLE_HS_CONN_HANDLE_NONE) {
                reset_conn_locked(event->enc_change.conn_handle);
            }
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "链路已加密 (认证=%d 绑定=%d 密钥=%u)", d.sec_state.authenticated,
                     d.sec_state.bonded, d.sec_state.key_size);
        } else {
            // 配对失败（Mac 端取消、配对码错误）：如实报告“未绑定”，界面提示配对未完成；
            // Mac 通常随后断开，DISCONNECT 会再报告真实的绑定状态。
            ESP_LOGW(TAG, "加密/配对失败: %d", event->enc_change.status);
            pager_event_t fail = { .type = PAGER_EV_LINK, .now_ms = pager_now_ms() };
            fail.u.link.link = PAGER_LINK_CONNECTED;
            fail.u.link.bonded = false;
            (void)pager_post(&fail, 50);
            return 0;
        }
        // 新配对的密钥可能在本事件之后才写入存储：以链路自身的 bonded 状态为准。
        pager_event_t ok = { .type = PAGER_EV_LINK, .now_ms = pager_now_ms() };
        ok.u.link.link = PAGER_LINK_CONNECTED;
        ok.u.link.bonded = d.sec_state.bonded || has_bonds();
        if (!pager_post(&ok, 50)) ESP_LOGW(TAG, "链路事件丢失（队列满）");
        // 加密完成后再请求省电连接参数（避免与配对过程抢时序）。
        bool fast;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        fast = s_fast;
        xSemaphoreGive(s_lock);
        apply_params(event->enc_change.conn_handle, fast);
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // Mac 端删除了配对后重新配对：删除旧绑定，允许重新配对。
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &d) == 0) {
            (void)ble_store_util_delete_peer(&d.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_tx_handle) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_conn == BLE_HS_CONN_HANDLE_NONE) {
                // 已绑定设备重连恢复 CCCD 时，SUBSCRIBE 可能先于 CONNECT 到达。
                reset_conn_locked(event->subscribe.conn_handle);
            }
            if (event->subscribe.conn_handle == s_conn) s_subscribed = event->subscribe.cur_notify;
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "TX 通知%s", event->subscribe.cur_notify ? "已开启" : "已关闭");
            wake_link_task();
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (event->mtu.conn_handle == s_conn) s_mtu = event->mtu.value;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "MTU=%u", event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(event->conn_update.conn_handle, &d) == 0) {
            ESP_LOGI(TAG, "连接参数：间隔 %u×1.25 ms，延迟 %u，超时 %u×10 ms", d.conn_itvl,
                     d.conn_latency, d.supervision_timeout);
        }
        return 0;
    }

    default:
        return 0;
    }
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "无法确定蓝牙地址: %d", rc);
        return;
    }
    start_advertising(true);
    ESP_LOGI(TAG, "开始广播 %s（%s）", s_id.name, has_bonds() ? "已有绑定" : "未配对");
    post_link(PAGER_LINK_ADVERTISING, 0);
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host 复位: %d", reason);
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

// ===========================================================================
// pager_link 任务：RX 重组/解码、hello/ping/超时、TX 切片通知
// ===========================================================================
static void send_ctl_json(size_t (*build)(char *, size_t), const char *what)
{
    char buf[24];
    size_t n = build(buf, sizeof(buf));
    if (n == 0 || pager_ble_send_json(buf, n) != ESP_OK) ESP_LOGW(TAG, "%s 入队失败", what);
}

static void send_hello(void)
{
    char buf[128];
    size_t n = pager_build_hello(buf, sizeof(buf), s_id.dev, s_fw);
    if (n == 0 || pager_ble_send_json(buf, n) != ESP_OK) ESP_LOGW(TAG, "hello 入队失败");
}

// 处理流缓冲中的全部字节。返回 false 表示流已损坏（超长帧），需要断开。
static bool drain_rx(uint32_t *last_rx_ms, bool *got_welcome)
{
    uint8_t chunk[128];
    size_t got;
    while ((got = xStreamBufferReceive(s_rx, chunk, sizeof(chunk), 0)) > 0) {
        *last_rx_ms = pager_now_ms();
        size_t off = 0;
        while (off < got) {
            size_t used = 0;
            pager_frame_result_t r = pager_frame_feed(&s_frame, chunk + off, got - off, &used);
            off += used;
            if (r == PF_OVERSIZE) {
                ESP_LOGW(TAG, "收到超长帧，断开链路");
                return false;
            }
            if (r != PF_JSON) break;
            pager_msg_t *m = calloc(1, sizeof(*m));
            if (m == NULL) {
                ESP_LOGE(TAG, "内存不足，丢弃一条消息");
                continue;
            }
            if (!pager_msg_decode(s_frame.buf, s_frame.payload_len, m) || m->type == PM_UNKNOWN ||
                m->type == PM_PONG) {
                pager_msg_release(m);
                free(m);
                continue;
            }
            if (m->type == PM_WELCOME) *got_welcome = true;
            pager_event_t ev = { .type = PAGER_EV_MSG, .now_ms = pager_now_ms() };
            ev.u.msg = m;
            if (!pager_post(&ev, 200)) {
                ESP_LOGW(TAG, "事件队列满，丢弃消息 %d", m->type);
                pager_msg_release(m);
                free(m);
            }
        }
    }
    return true;
}

// 尽量发送发送环中的字节。返回 true 表示仍有数据但暂时发不出去（拥塞）。
static bool pump_tx(void)
{
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint16_t conn = s_conn;
        bool ready = s_subscribed && conn != BLE_HS_CONN_HANDLE_NONE;
        size_t max = (size_t)(s_mtu > 3 ? s_mtu - 3 : 20);
        if (max > sizeof(s_chunk)) max = sizeof(s_chunk);
        size_t n = ready ? pager_ring_peek(&s_tx, s_chunk, max) : 0;
        xSemaphoreGive(s_lock);
        if (n == 0) return false;
        // 拥塞控制：mbuf 池快耗尽时先停下，避免发送把接收所需的缓冲吃光。
        if (os_msys_num_free() < TX_MBUF_LOW_WATER) return true;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(s_chunk, (uint16_t)n);
        if (om == NULL) return true;
        int rc = ble_gatts_notify_custom(conn, s_tx_handle, om);   // 无论成败都会释放 om
        if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) return true;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (conn == s_conn) {
            if (rc == 0) {
                pager_ring_consume(&s_tx, n);
            } else {
                ESP_LOGW(TAG, "notify 失败: %d，丢弃发送缓冲", rc);
                pager_ring_clear(&s_tx);
            }
        }
        xSemaphoreGive(s_lock);
        if (rc != 0) return false;
    }
}

static void link_task(void *arg)
{
    (void)arg;
    uint32_t seen_gen = 0;
    bool hello_sent = false;
    bool got_welcome = false;
    uint32_t last_hello = 0;
    uint32_t last_rx = 0;
    uint32_t last_ping = 0;
    bool congested = false;

    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(congested ? TX_RETRY_MS : IDLE_WAIT_MS));
        uint32_t now = pager_now_ms();

        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint32_t gen = s_gen;
        bool connected = s_conn != BLE_HS_CONN_HANDLE_NONE;
        bool subscribed = s_subscribed;
        bool overflow = s_rx_overflow;
        s_rx_overflow = false;
        xSemaphoreGive(s_lock);

        if (gen != seen_gen) {
            // 新连接：丢弃上一条链路残留的半帧与未读字节，重新开始字节流。
            seen_gen = gen;
            hello_sent = false;
            got_welcome = false;
            last_hello = 0;
            pager_frame_rx_reset(&s_frame);
            (void)xStreamBufferReset(s_rx);
            last_rx = now;
        }
        if (!connected) {
            hello_sent = false;
            got_welcome = false;
            congested = false;
            continue;
        }
        bool ok = !overflow && drain_rx(&last_rx, &got_welcome);
        if (subscribed && !hello_sent) {
            send_hello();
            hello_sent = true;
            last_hello = now;
            last_rx = now;
            last_ping = now;
            ESP_LOGI(TAG, "已发送 hello（%s）", s_id.dev);
        } else if (subscribed && !got_welcome && now - last_hello >= 3000) {
            // 已绑定重连时，NimBLE 恢复 CCCD 可能早于桥接重新发现服务/订阅；
            // 收到 welcome 前每 3 s 重发一次 hello（桥接收到重复 hello 会忽略）。
            send_hello();
            last_hello = now;
            ESP_LOGI(TAG, "重发 hello（%s）", s_id.dev);
        }
        if (hello_sent && now - last_ping >= PING_PERIOD_MS) {
            send_ctl_json(pager_build_ping, "ping");
            last_ping = now;
        }
        if (hello_sent && now - last_rx > RX_SILENCE_MS) {
            ESP_LOGW(TAG, "%d s 未收到数据，断开链路", RX_SILENCE_MS / 1000);
            ok = false;
            last_rx = now;   // 断开期间不重复请求
        }
        if (!ok) {
            if (overflow) ESP_LOGW(TAG, "接收缓冲溢出，断开链路");
            request_ctl(CTL_TERMINATE);
        }
        congested = pump_tx();
    }
}

// ===========================================================================
// 公共接口
// ===========================================================================
esp_err_t pager_ble_ident(pager_ble_ident_t *out)
{
    uint8_t mac[6] = { 0 };
    esp_err_t err = esp_read_mac(mac, ESP_MAC_BT);
    if (err != ESP_OK) return err;
    snprintf(out->name, sizeof(out->name), "AlmaPager-%02X%02X", mac[4], mac[5]);
    snprintf(out->addr, sizeof(out->addr), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
             mac[2], mac[3], mac[4], mac[5]);
    snprintf(out->dev, sizeof(out->dev), "AP-%02X%02X%02X", mac[3], mac[4], mac[5]);
    return ESP_OK;
}

esp_err_t pager_ble_start(const pager_ble_ident_t *id, const char *fw)
{
    if (s_lock != NULL) return ESP_ERR_INVALID_STATE;
    s_id = *id;
    snprintf(s_fw, sizeof(s_fw), "%s", fw ? fw : "");
    pager_ring_init(&s_tx, s_tx_buf, sizeof(s_tx_buf));
    s_lock = xSemaphoreCreateMutex();
    s_rx = xStreamBufferCreate(RX_STREAM_SIZE, 1);
    if (s_lock == NULL || s_rx == NULL) return ESP_ERR_NO_MEM;
    pager_frame_rx_reset(&s_frame);

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NimBLE 初始化失败: %s", esp_err_to_name(err));
        return err;
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_sc_only = 1;
    ble_hs_cfg.sm_sec_lvl = 4;   // 加密 + 认证 + LE Secure Connections
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_services);
    if (rc == 0) rc = ble_gatts_add_svcs(s_services);
    if (rc == 0) rc = ble_svc_gap_device_name_set(s_id.name);
    if (rc != 0) {
        ESP_LOGE(TAG, "注册 GATT 服务失败: %d", rc);
        return ESP_FAIL;
    }
    ble_store_config_init();
    ble_npl_event_init(&s_ctl_ev, ctl_event, NULL);

    if (xTaskCreate(link_task, "pager_link", LINK_TASK_STACK, NULL, LINK_TASK_PRIO,
                    &s_link_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

static esp_err_t enqueue(uint8_t type, const void *payload, size_t len, size_t reserve)
{
    uint8_t hdr[PAGER_FRAME_HDR_LEN];
    if (!pager_frame_header(type, len, hdr)) return ESP_ERR_INVALID_SIZE;
    if (s_lock == NULL) return ESP_ERR_INVALID_STATE;
    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_subscribed) {
        err = ESP_ERR_INVALID_STATE;
    } else if (pager_ring_space(&s_tx) < sizeof(hdr) + len + reserve ||
               !pager_ring_write2(&s_tx, hdr, sizeof(hdr), payload, len)) {
        err = ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) wake_link_task();
    return err;
}

esp_err_t pager_ble_send_json(const char *json, size_t len)
{
    return enqueue(PAGER_FRAME_JSON, json, len, 0);
}

esp_err_t pager_ble_send_audio(uint8_t type, const uint8_t *payload, size_t len,
                               uint32_t timeout_ms)
{
    if (type != PAGER_FRAME_AUDIO && type != PAGER_FRAME_ADPCM) return ESP_ERR_INVALID_ARG;
    uint32_t start = pager_now_ms();
    for (;;) {
        esp_err_t err = enqueue(type, payload, len, TX_JSON_RESERVE);
        if (err != ESP_ERR_NO_MEM || pager_now_ms() - start >= timeout_ms) return err;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void pager_ble_forget(void)
{
    if (s_lock == NULL) return;
    request_ctl(CTL_FORGET);
}

void pager_ble_set_fast(bool fast)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_fast != fast;
    s_fast = fast;
    xSemaphoreGive(s_lock);
    if (changed) request_ctl(CTL_PARAMS);
}
