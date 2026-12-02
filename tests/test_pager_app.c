// tests/test_pager_app.c —— 应用状态机逐键场景测试（审批/提问/语音/通知/背光/菜单/BLE 配对）。
#include <stdlib.h>

#include "pager_app.h"
#include "pager_test.h"

static pager_app_t g_app;
static pager_actions_t g_out;
static uint32_t g_now = 1000;

static void ev_raw(pager_event_t *e)
{
    e->now_ms = g_now;
    pager_app_handle(&g_app, e, &g_out);
}

static void key(pager_key_t k, pager_key_event_t kev)
{
    pager_event_t e = { .type = PAGER_EV_KEY };
    e.u.key.key = k;
    e.u.key.ev = kev;
    ev_raw(&e);
}

static void advance(uint32_t ms)
{
    // 以 100 ms 节拍推进时间，模拟应用任务的周期 tick。
    uint32_t end = g_now + ms;
    while (g_now < end) {
        g_now += 100;
        pager_event_t e = { .type = PAGER_EV_TICK };
        ev_raw(&e);
    }
}

static void msg(const char *json)
{
    pager_msg_t *m = calloc(1, sizeof(*m));
    if (!pager_msg_decode(json, strlen(json), m)) {
        fprintf(stderr, "decode failed: %s\n", json);
        g_pager_failures++;
    }
    pager_event_t e = { .type = PAGER_EV_MSG };
    e.u.msg = m;
    ev_raw(&e);
    free(m);   // reducer 已释放 item；msg 结构体本身由调用方释放
}

static void link_ex(pager_link_t l, bool bonded, uint32_t passkey)
{
    pager_event_t e = { .type = PAGER_EV_LINK };
    e.u.link.link = l;
    e.u.link.bonded = bonded;
    e.u.link.passkey = passkey;
    ev_raw(&e);
}

// 已绑定设备的链路变化。
static void link_to(pager_link_t l)
{
    link_ex(l, true, 0);
}

static void rec_done(uint32_t seq, pager_rec_result_t r, uint32_t dur)
{
    pager_event_t e = { .type = PAGER_EV_REC_DONE };
    e.u.rec.seq = seq;
    e.u.rec.result = r;
    e.u.rec.duration_ms = dur;
    ev_raw(&e);
}

// 找到第一个指定类型的动作；没有返回 NULL。
static const pager_action_t *find(pager_action_type_t t)
{
    for (unsigned i = 0; i < g_out.count; ++i) {
        if (g_out.list[i].type == t) return &g_out.list[i];
    }
    return NULL;
}

static const char *sent(void)
{
    const pager_action_t *a = find(PAGER_ACT_SEND_JSON);
    return a ? a->text : NULL;
}

static void click(pager_key_t k)
{
    key(k, PAGER_KEV_PRESS);
    key(k, PAGER_KEV_RELEASE);
    key(k, PAGER_KEV_CLICK);
}

static void setup_online(void)
{
    pager_app_deinit(&g_app);
    g_now = 1000;
    pager_app_init(&g_app, "AP-000001", "2.0.0", "AlmaPager-0001", "AA:BB:CC:DD:00:01", 2, 1,
                   g_now);
    link_to(PAGER_LINK_CONNECTED);
    msg("{\"t\":\"welcome\",\"name\":\"Mac\"}");
}

static void test_approval_allow_requires_confirm(void)
{
    setup_online();
    msg("{\"t\":\"approval\",\"id\":\"r1\",\"thread\":\"t\",\"title\":\"T\",\"tool\":\"Bash\",\"detail\":\"ls\"}");
    CHECK_INT(g_app.screen, PAGER_SCR_ITEM);   // 首页空闲时自动打开
    CHECK(find(PAGER_ACT_CHIME) && find(PAGER_ACT_CHIME)->arg == PAGER_CHIME_ALERT);
    click(PAGER_KEY_OK);
    CHECK_INT(g_app.overlay, PAGER_OV_CONFIRM_ALLOW);
    CHECK(sent() == NULL);                      // 第一次 OK 只打开确认
    click(PAGER_KEY_OK);                        // 防连按窗口内：忽略
    CHECK(sent() == NULL);
    advance(700);
    click(PAGER_KEY_OK);
    CHECK_STR(sent(), "{\"t\":\"approve\",\"id\":\"r1\",\"action\":\"allow_once\"}");
    CHECK(pager_app_view_item(&g_app)->locked);
    advance(700);
    click(PAGER_KEY_OK);                        // 已锁定：不能再次决定
    CHECK(sent() == NULL);
    click(PAGER_KEY_DOWN);
    CHECK(sent() == NULL);
    msg("{\"t\":\"result\",\"ref\":\"r1\",\"ok\":true}");
    CHECK_INT(g_app.queue.count, 0);
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
    CHECK_INT(g_app.history_count, 1);
    CHECK(strstr(g_app.history[0].text, "已允许") != NULL);
}

static void test_double_press_cannot_approve(void)
{
    setup_online();
    msg("{\"t\":\"approval\",\"id\":\"r1\",\"title\":\"T\"}");
    key(PAGER_KEY_OK, PAGER_KEV_DOUBLE);
    CHECK_INT(g_app.overlay, PAGER_OV_CONFIRM_ALLOW);
    key(PAGER_KEY_OK, PAGER_KEV_DOUBLE);
    CHECK(sent() == NULL);
    // 确认浮层超时自动关闭
    advance(PAGER_CONFIRM_TIMEOUT_MS + 200);
    CHECK_INT(g_app.overlay, PAGER_OV_NONE);
}

static void test_deny_and_failure_unlocks(void)
{
    setup_online();
    msg("{\"t\":\"approval\",\"id\":\"r2\",\"title\":\"T\"}");
    click(PAGER_KEY_DOWN);
    CHECK_STR(sent(), "{\"t\":\"approve\",\"id\":\"r2\",\"action\":\"deny\"}");
    msg("{\"t\":\"result\",\"ref\":\"r2\",\"ok\":false,\"err\":\"expired\"}");
    CHECK(!pager_app_view_item(&g_app)->locked);
    CHECK(strstr(g_app.toast, "expired") != NULL);
    // 再次拒绝后等不到结果：超时解锁
    click(PAGER_KEY_DOWN);
    CHECK(pager_app_view_item(&g_app)->locked);
    advance(PAGER_RESULT_TIMEOUT_MS + 300);
    CHECK(!pager_app_view_item(&g_app)->locked);
    // gone 移除并回首页
    msg("{\"t\":\"gone\",\"id\":\"r2\"}");
    CHECK_INT(g_app.queue.count, 0);
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
}

static void test_offline_cannot_send(void)
{
    setup_online();
    msg("{\"t\":\"approval\",\"id\":\"r3\",\"title\":\"T\"}");
    link_to(PAGER_LINK_ADVERTISING);
    click(PAGER_KEY_DOWN);
    CHECK(sent() == NULL);
    CHECK(!pager_app_view_item(&g_app)->locked);
    CHECK(g_app.toast[0] != '\0');
}

static void test_question_single_multi_voice_submit(void)
{
    setup_online();
    msg("{\"t\":\"question\",\"id\":\"q1\",\"thread\":\"th\",\"title\":\"Q\",\"qs\":["
        "{\"q\":\"单选\",\"opts\":[\"A\",\"B\"]},"
        "{\"q\":\"多选\",\"multi\":true,\"opts\":[\"x\",\"y\",\"z\"]},"
        "{\"q\":\"说说看\",\"custom\":true}]}");
    pager_item_t *it = pager_app_view_item(&g_app);
    CHECK(it != NULL);
    // Q1：DOWN 到 B，OK 选定并自动进入下一题
    click(PAGER_KEY_DOWN);
    click(PAGER_KEY_OK);
    CHECK_INT(it->answers[0].sel_mask, 0x2);
    CHECK_INT(it->q_index, 1);
    // Q2：行 = x,y,z,下一题,拒绝。直接“下一题”应提示至少选一项
    pager_row_t rows[10];
    CHECK_INT(pager_app_question_rows(it, 1, rows, 10), 5);
    click(PAGER_KEY_UP);   // 光标 0 → 4（拒绝）
    click(PAGER_KEY_UP);   // → 3（下一题）
    click(PAGER_KEY_OK);
    CHECK_INT(it->q_index, 1);
    CHECK(strstr(g_app.toast, "至少") != NULL);
    g_app.cursor = 0;
    click(PAGER_KEY_OK);              // 选 x
    click(PAGER_KEY_DOWN);
    click(PAGER_KEY_DOWN);
    click(PAGER_KEY_OK);              // 选 z
    click(PAGER_KEY_OK);              // 再按取消 z
    click(PAGER_KEY_OK);              // 再按选 z
    CHECK_INT(it->answers[1].sel_mask, 0x5);
    click(PAGER_KEY_DOWN);            // → 下一题
    click(PAGER_KEY_OK);
    CHECK_INT(it->q_index, 2);
    // Q3：无选项、允许自定义 → 长按 OK 录音
    key(PAGER_KEY_OK, PAGER_KEV_PRESS);
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    CHECK_STR(sent(), "{\"t\":\"voice_begin\",\"seq\":1,\"ctx\":\"answer\",\"id\":\"q1\"}");
    CHECK(find(PAGER_ACT_REC_START) && find(PAGER_ACT_REC_START)->arg == 1);
    CHECK_INT(g_app.screen, PAGER_SCR_VOICE);
    advance(1500);
    key(PAGER_KEY_OK, PAGER_KEV_RELEASE);
    CHECK(find(PAGER_ACT_REC_STOP) != NULL);
    rec_done(1, PAGER_REC_ENDED, 1500);
    CHECK_STR(sent(), "{\"t\":\"voice_end\",\"seq\":1}");
    CHECK_INT(g_app.voice, PAGER_VOICE_WAIT_ASR);
    msg("{\"t\":\"asr\",\"seq\":99,\"ok\":true,\"text\":\"wrong seq\"}");
    CHECK_INT(g_app.voice, PAGER_VOICE_WAIT_ASR);   // seq 不符：忽略
    msg("{\"t\":\"asr\",\"seq\":1,\"ok\":true,\"text\":\"用第二个方案\"}");
    CHECK_INT(g_app.voice, PAGER_VOICE_REVIEW);
    CHECK_STR(g_app.voice_text, "用第二个方案");
    click(PAGER_KEY_OK);              // 使用识别结果
    CHECK_INT(it->answers[2].voice_seq, 1);
    CHECK_INT(g_app.overlay, PAGER_OV_CONFIRM_SUBMIT);
    advance(700);
    click(PAGER_KEY_OK);
    CHECK_STR(sent(), "{\"t\":\"answer\",\"id\":\"q1\",\"answers\":[{\"sel\":[1]},{\"sel\":[0,2]},{\"seq\":1}]}");
    CHECK(it->locked);
    msg("{\"t\":\"result\",\"ref\":\"q1\",\"ok\":true}");
    CHECK_INT(g_app.queue.count, 0);
}

static void test_question_decline_and_review_back(void)
{
    setup_online();
    msg("{\"t\":\"question\",\"id\":\"q2\",\"qs\":[{\"q\":\"a\",\"opts\":[\"A\"]}]}");
    click(PAGER_KEY_OK);   // 选 A → 提交确认
    CHECK_INT(g_app.overlay, PAGER_OV_CONFIRM_SUBMIT);
    click(PAGER_KEY_DOWN); // 返回修改
    CHECK_INT(g_app.overlay, PAGER_OV_NONE);
    click(PAGER_KEY_DOWN); // 光标 → 拒绝回答
    click(PAGER_KEY_OK);
    CHECK_STR(sent(), "{\"t\":\"decline\",\"id\":\"q2\"}");
    // 不支持自定义的题，长按 OK 不录音
    msg("{\"t\":\"question\",\"id\":\"q3\",\"qs\":[{\"q\":\"a\",\"opts\":[\"A\"]}]}");
    key(PAGER_KEY_DOWN, PAGER_KEV_LONG);   // 返回首页
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
}

static void test_done_voice_reply(void)
{
    setup_online();
    msg("{\"t\":\"done\",\"thread\":\"th7\",\"title\":\"写周报\",\"text\":\"已完成\",\"err\":false}");
    CHECK_INT(g_app.screen, PAGER_SCR_ITEM);   // 无待决定条目时自动打开
    CHECK(find(PAGER_ACT_CHIME)->arg == PAGER_CHIME_DONE);
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    CHECK_STR(sent(), "{\"t\":\"voice_begin\",\"seq\":1,\"ctx\":\"thread\",\"id\":\"th7\"}");
    CHECK(find(PAGER_ACT_LINK_FAST) && find(PAGER_ACT_LINK_FAST)->arg == 1);
    advance(2000);
    key(PAGER_KEY_OK, PAGER_KEV_RELEASE);
    rec_done(1, PAGER_REC_ENDED, 2000);
    CHECK(find(PAGER_ACT_LINK_FAST) && find(PAGER_ACT_LINK_FAST)->arg == 0);
    msg("{\"t\":\"asr\",\"seq\":1,\"ok\":true,\"text\":\"再加一段总结\"}");
    click(PAGER_KEY_OK);
    CHECK_STR(sent(), "{\"t\":\"voice_commit\",\"seq\":1}");
    CHECK_INT(g_app.voice, PAGER_VOICE_COMMITTING);
    msg("{\"t\":\"result\",\"ref\":1,\"ok\":true}");
    CHECK_INT(g_app.voice, PAGER_VOICE_IDLE);
    CHECK_INT(g_app.queue.count, 0);
    CHECK(strstr(g_app.history[0].text, "已回复") != NULL);
}

static void test_short_recording_cancels(void)
{
    setup_online();
    msg("{\"t\":\"done\",\"thread\":\"th\",\"title\":\"x\",\"text\":\"y\"}");
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    key(PAGER_KEY_OK, PAGER_KEV_RELEASE);
    rec_done(1, PAGER_REC_ENDED, 100);
    CHECK_STR(sent(), "{\"t\":\"voice_cancel\",\"seq\":1}");
    CHECK_INT(g_app.screen, PAGER_SCR_ITEM);
    // 断线中的录音：放弃并显示错误
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    link_to(PAGER_LINK_ADVERTISING);
    CHECK(find(PAGER_ACT_REC_CANCEL) != NULL);
    CHECK_INT(g_app.voice, PAGER_VOICE_ERROR);
}

static void test_priority_and_no_focus_steal(void)
{
    setup_online();
    msg("{\"t\":\"done\",\"thread\":\"d1\",\"title\":\"d\",\"text\":\"\"}");
    CHECK_INT(g_app.screen, PAGER_SCR_ITEM);
    // 用户在看完成通知时来了审批：不抢焦点，但队列排序把审批放第一
    msg("{\"t\":\"approval\",\"id\":\"a1\",\"title\":\"A\"}");
    CHECK_INT(pager_app_view_item(&g_app)->kind, PAGER_ITEM_DONE);
    CHECK_INT(pager_queue_at(&g_app.queue, 0)->kind, PAGER_ITEM_APPROVAL);
    CHECK_INT(pager_app_view_pos(&g_app), 2);
    click(PAGER_KEY_OK);   // 已读 → 自动跳到剩下的审批
    CHECK_INT(pager_app_view_item(&g_app)->kind, PAGER_ITEM_APPROVAL);
    // 重连握手：桥接重发权威列表，旧待决定条目清空
    msg("{\"t\":\"welcome\",\"name\":\"Mac\"}");
    CHECK_INT(g_app.queue.count, 0);
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
}

static void test_backlight_and_wake_swallow(void)
{
    setup_online();
    advance(PAGER_DIM_AFTER_MS + 200);
    CHECK_INT(g_app.backlight, PAGER_BL_DIM);
    advance(PAGER_OFF_AFTER_MS - PAGER_DIM_AFTER_MS);
    CHECK_INT(g_app.backlight, PAGER_BL_OFF);
    // 熄屏后长按 OK：只唤醒，不进入菜单
    key(PAGER_KEY_OK, PAGER_KEV_PRESS);
    CHECK_INT(g_app.backlight, PAGER_BL_FULL);
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    key(PAGER_KEY_OK, PAGER_KEV_RELEASE);
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
    // 之后的长按正常生效
    key(PAGER_KEY_OK, PAGER_KEV_PRESS);
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    CHECK_INT(g_app.screen, PAGER_SCR_MENU);
    // 新提醒也会点亮屏幕
    key(PAGER_KEY_DOWN, PAGER_KEV_LONG);
    advance(PAGER_OFF_AFTER_MS + 200);
    CHECK_INT(g_app.backlight, PAGER_BL_OFF);
    msg("{\"t\":\"approval\",\"id\":\"w1\",\"title\":\"W\"}");
    CHECK_INT(g_app.backlight, PAGER_BL_FULL);
    CHECK(find(PAGER_ACT_BACKLIGHT) != NULL);
    CHECK_INT(g_app.screen, PAGER_SCR_ITEM);
}

static void test_menu_and_pairing(void)
{
    pager_app_deinit(&g_app);
    g_now = 1000;
    pager_app_init(&g_app, "AP-1", "fw", "AlmaPager-0001", "AA:BB:CC:DD:00:01", 2, 0, g_now);
    CHECK_INT(g_app.voice_next_seq, 1);   // seed 0 视为 1
    CHECK_INT(g_app.link.link, PAGER_LINK_OFF);
    link_ex(PAGER_LINK_ADVERTISING, false, 0);
    CHECK(!pager_app_paired(&g_app));
    click(PAGER_KEY_OK);   // 首页无条目且未配对：提示去 Mac 上配对
    CHECK(strstr(g_app.toast, "Mac") != NULL);
    // Mac 发起配对：卡片显示配对码（屏幕熄灭也会被唤醒）
    advance(PAGER_OFF_AFTER_MS + 200);
    CHECK_INT(g_app.backlight, PAGER_BL_OFF);
    link_ex(PAGER_LINK_PAIRING, false, 123456);
    CHECK_INT(g_app.screen, PAGER_SCR_PAIR);
    CHECK_INT(g_app.link.passkey, 123456);
    CHECK(find(PAGER_ACT_BACKLIGHT) && find(PAGER_ACT_BACKLIGHT)->arg == PAGER_BL_FULL);
    CHECK(find(PAGER_ACT_CHIME) != NULL);
    // 加密完成、绑定写入：离开配对页并提示成功；welcome 后在线
    link_ex(PAGER_LINK_CONNECTED, true, 0);
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
    CHECK_STR(g_app.toast, "配对成功");
    CHECK(pager_app_paired(&g_app));
    msg("{\"t\":\"welcome\",\"name\":\"Mac\"}");
    CHECK_INT(g_app.link.link, PAGER_LINK_ONLINE);
    CHECK_STR(g_app.mac_name, "Mac");
    // 链路层重复报告“已连接”不会降级在线状态
    link_ex(PAGER_LINK_CONNECTED, true, 0);
    CHECK_INT(g_app.link.link, PAGER_LINK_ONLINE);
    // 菜单：音量循环
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    CHECK_INT(g_app.screen, PAGER_SCR_MENU);
    click(PAGER_KEY_OK);
    CHECK_INT(g_app.volume, 3);
    CHECK(find(PAGER_ACT_SAVE_VOLUME)->arg == 3);
    click(PAGER_KEY_OK);
    CHECK_INT(g_app.volume, 0);
    CHECK(find(PAGER_ACT_CHIME) == NULL);   // 静音时不试听
    // 忘记配对需要确认，且有防连按窗口
    click(PAGER_KEY_DOWN);
    CHECK_INT(g_app.cursor, PAGER_MENU_FORGET);
    click(PAGER_KEY_OK);
    CHECK_INT(g_app.overlay, PAGER_OV_CONFIRM_FORGET);
    click(PAGER_KEY_OK);
    CHECK(find(PAGER_ACT_FORGET_PAIRING) == NULL);
    advance(700);
    click(PAGER_KEY_OK);
    CHECK(find(PAGER_ACT_FORGET_PAIRING) != NULL);
    CHECK(!pager_app_paired(&g_app));
    CHECK_STR(g_app.mac_name, "");
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
    // 设备信息浮层：任意键关闭
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    click(PAGER_KEY_DOWN);
    click(PAGER_KEY_DOWN);
    CHECK_INT(g_app.cursor, PAGER_MENU_INFO);
    click(PAGER_KEY_OK);
    CHECK_INT(g_app.overlay, PAGER_OV_INFO);
    click(PAGER_KEY_UP);
    CHECK_INT(g_app.overlay, PAGER_OV_NONE);
}

static void test_pairing_failure_and_late_welcome(void)
{
    pager_app_deinit(&g_app);
    g_now = 1000;
    pager_app_init(&g_app, "AP-1", "fw", "AlmaPager-0001", "AA:BB:CC:DD:00:01", 2, 77, g_now);
    link_ex(PAGER_LINK_ADVERTISING, false, 0);
    link_ex(PAGER_LINK_PAIRING, false, 654321);
    CHECK_INT(g_app.screen, PAGER_SCR_PAIR);
    // Mac 取消配对或输错配对码：链路断开，回首页并提示
    link_ex(PAGER_LINK_ADVERTISING, false, 0);
    CHECK_INT(g_app.screen, PAGER_SCR_HOME);
    CHECK_STR(g_app.toast, "配对未完成");
    // 断线后迟到的 welcome 不能把状态改成在线
    msg("{\"t\":\"welcome\",\"name\":\"Mac\"}");
    CHECK(g_app.link.link != PAGER_LINK_ONLINE);
    // 链路层不能直接上报 ONLINE（只有 welcome 能）
    link_ex(PAGER_LINK_ONLINE, true, 0);
    CHECK_INT(g_app.link.link, PAGER_LINK_CONNECTED);
    // seq 从调用方给的随机起点开始
    msg("{\"t\":\"welcome\",\"name\":\"Mac\"}");
    msg("{\"t\":\"done\",\"thread\":\"th\",\"title\":\"d\",\"text\":\"x\"}");
    CHECK_INT(g_app.screen, PAGER_SCR_ITEM);
    key(PAGER_KEY_OK, PAGER_KEV_LONG);
    CHECK_STR(sent(), "{\"t\":\"voice_begin\",\"seq\":77,\"ctx\":\"thread\",\"id\":\"th\"}");
}

static void test_queue_overflow_toast(void)
{
    setup_online();
    char json[96];
    for (int i = 0; i < PAGER_QUEUE_CAP + 1; ++i) {
        snprintf(json, sizeof(json), "{\"t\":\"approval\",\"id\":\"x%d\",\"title\":\"t\"}", i);
        msg(json);
    }
    CHECK_INT(g_app.queue.count, PAGER_QUEUE_CAP);
    CHECK(strstr(g_app.toast, "Mac") != NULL);
    CHECK_INT(pager_app_view_pos(&g_app), 1);   // 仍停留在第一条（最早的审批）
}

int main(void)
{
    test_approval_allow_requires_confirm();
    test_double_press_cannot_approve();
    test_deny_and_failure_unlocks();
    test_offline_cannot_send();
    test_question_single_multi_voice_submit();
    test_question_decline_and_review_back();
    test_done_voice_reply();
    test_short_recording_cancels();
    test_priority_and_no_focus_steal();
    test_backlight_and_wake_swallow();
    test_menu_and_pairing();
    test_pairing_failure_and_late_welcome();
    test_queue_overflow_toast();
    pager_app_deinit(&g_app);
    PAGER_TEST_DONE("test_pager_app");
}
