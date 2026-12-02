// main/pager_app.c —— Alma 传呼机应用状态机实现。详见 pager_app.h。
//
// 约定：所有函数只修改 app 与 out，不做任何 I/O。新增屏幕/按键时，同步更新
// pager_app.h 顶部的按键表、pager_ui.c 的提示栏文案，以及 tests/test_pager_app.c。
#include "pager_app.h"

#include <stdio.h>
#include <string.h>

#include "pager_utf8.h"

// ===========================================================================
// 小工具
// ===========================================================================
static pager_action_t *act(pager_actions_t *out, pager_action_type_t type, int32_t arg)
{
    if (out->count >= PAGER_MAX_ACTIONS) return NULL;   // 每个事件最多 6 个动作，设计上不会超
    pager_action_t *a = &out->list[out->count++];
    a->type = type;
    a->arg = arg;
    a->text[0] = '\0';
    return a;
}

// 申请一个 SEND_JSON 动作并返回其缓冲；调用方用 builder 填充。
static pager_action_t *act_json(pager_actions_t *out)
{
    return act(out, PAGER_ACT_SEND_JSON, 0);
}

// 拼接 a + b 到 dst。超长时在完整 UTF-8 码点处截断并加“…”，绝不切开多字节字符
// （snprintf 按字节截断会产生非法 UTF-8）。
static void join_text(char *dst, size_t size, const char *a, const char *b)
{
    if (size == 0) return;
    size_t n = pager_utf8_sanitize(dst, size, a, a ? strlen(a) : 0, 0, true);
    if (b && n + 1 < size) pager_utf8_sanitize(dst + n, size - n, b, strlen(b), 0, true);
}

static void copy_str(char *dst, size_t size, const char *src)
{
    join_text(dst, size, src, NULL);
}

static void toast(pager_app_t *app, const char *text, bool ok)
{
    copy_str(app->toast, sizeof(app->toast), text);
    app->toast_ok = ok;
    app->toast_until_ms = app->now_ms + PAGER_TOAST_MS;
}

static void history_add(pager_app_t *app, const char *prefix, const char *title, bool ok)
{
    memmove(&app->history[1], &app->history[0],
            sizeof(app->history[0]) * (PAGER_HISTORY_LEN - 1));
    char head[48];
    join_text(head, sizeof(head), prefix, " · ");
    join_text(app->history[0].text, sizeof(app->history[0].text), head, title);
    app->history[0].ok = ok;
    if (app->history_count < PAGER_HISTORY_LEN) app->history_count++;
}

// 记录用户活动/新提醒：点亮背光并重置空闲计时。
static void activity(pager_app_t *app, pager_actions_t *out)
{
    app->last_activity_ms = app->now_ms;
    if (app->backlight != PAGER_BL_FULL) {
        app->backlight = PAGER_BL_FULL;
        act(out, PAGER_ACT_BACKLIGHT, PAGER_BL_FULL);
    }
}

static bool online(const pager_app_t *app)
{
    return app->link.link == PAGER_LINK_ONLINE;
}

pager_item_t *pager_app_view_item(const pager_app_t *app)
{
    int idx = pager_queue_find_uid(&app->queue, app->view_uid);
    return idx < 0 ? NULL : pager_queue_at(&app->queue, (unsigned)idx);
}

unsigned pager_app_view_pos(const pager_app_t *app)
{
    int idx = pager_queue_find_uid(&app->queue, app->view_uid);
    return idx < 0 ? 0 : (unsigned)idx + 1;
}

uint8_t pager_volume_percent(uint8_t level)
{
    static const uint8_t PCT[PAGER_VOLUME_LEVELS] = { 0, 45, 70, 90 };
    return PCT[level < PAGER_VOLUME_LEVELS ? level : PAGER_VOLUME_LEVELS - 1];
}

const char *pager_volume_name(uint8_t level)
{
    static const char *const NAMES[PAGER_VOLUME_LEVELS] = { "静音", "低", "中", "高" };
    return NAMES[level < PAGER_VOLUME_LEVELS ? level : PAGER_VOLUME_LEVELS - 1];
}

unsigned pager_app_question_rows(const pager_item_t *item, unsigned q, pager_row_t *rows,
                                 unsigned max_rows)
{
    if (item == NULL || item->kind != PAGER_ITEM_QUESTION || q >= item->n_questions) return 0;
    const pager_question_t *qq = &item->questions[q];
    unsigned n = 0;
#define ADD(k, i) do { if (n < max_rows) { rows[n].kind = (k); rows[n].index = (uint8_t)(i); } n++; } while (0)
    for (unsigned o = 0; o < qq->n_opts; ++o) ADD(PAGER_ROW_OPTION, o);
    if (qq->custom) ADD(PAGER_ROW_VOICE, 0);
    if (qq->multi || qq->n_opts == 0) ADD(PAGER_ROW_NEXT, 0);
    ADD(PAGER_ROW_DECLINE, 0);
#undef ADD
    return n < max_rows ? n : max_rows;
}

// ===========================================================================
// 导航
// ===========================================================================
static void go_home(pager_app_t *app)
{
    app->screen = PAGER_SCR_HOME;
    app->overlay = PAGER_OV_NONE;
    app->view_uid = 0;
    app->scroll = 0;
    if (app->home_sel >= app->queue.count) app->home_sel = 0;
}

static void open_item(pager_app_t *app, uint32_t uid)
{
    app->screen = PAGER_SCR_ITEM;
    app->overlay = PAGER_OV_NONE;
    app->view_uid = uid;
    app->scroll = 0;
    app->cursor = 0;
}

// 当前查看的条目被移除后：打开队列中的下一条（同一位置），没有则回首页。
static void after_view_removed(pager_app_t *app, int removed_index)
{
    if (app->screen != PAGER_SCR_ITEM && app->screen != PAGER_SCR_VOICE) return;
    if (app->queue.count == 0) {
        go_home(app);
        return;
    }
    unsigned idx = removed_index < 0 ? 0 : (unsigned)removed_index;
    if (idx >= app->queue.count) idx = 0;
    open_item(app, pager_queue_at(&app->queue, idx)->uid);
}

// 删除条目并按需切换界面。
static void remove_item(pager_app_t *app, uint32_t uid)
{
    int idx = pager_queue_find_uid(&app->queue, uid);
    if (idx < 0) return;
    bool viewing = app->view_uid == uid;
    pager_queue_remove_uid(&app->queue, uid);
    if (app->home_sel >= app->queue.count) app->home_sel = 0;
    if (viewing) after_view_removed(app, idx);
}

static void lock_item(pager_app_t *app, pager_item_t *it, pager_decision_t decision)
{
    it->locked = true;
    it->locked_at_ms = app->now_ms;
    it->decision = (uint8_t)decision;
}

// ===========================================================================
// 语音
// ===========================================================================
static void start_voice(pager_app_t *app, pager_actions_t *out, bool thread_ctx,
                        const char *target, uint8_t q)
{
    if (!online(app)) {
        toast(app, "未连接 Mac，暂不能语音", false);
        return;
    }
    if (target == NULL || target[0] == '\0') {
        toast(app, "此消息无法语音回复", false);
        return;
    }
    uint32_t seq = app->voice_next_seq++;
    if (app->voice_next_seq == 0) app->voice_next_seq = 1;
    pager_action_t *a = act_json(out);
    if (a == NULL || pager_build_voice_begin(a->text, sizeof(a->text), seq, thread_ctx,
                                             target) == 0) {
        if (a) out->count--;   // 回收未填充的动作
        toast(app, "无法开始录音", false);
        return;
    }
    act(out, PAGER_ACT_LINK_FAST, 1);
    act(out, PAGER_ACT_REC_START, (int32_t)seq);
    app->voice_seq = seq;
    app->voice_thread_ctx = thread_ctx;
    app->voice_q = q;
    copy_str(app->voice_target, sizeof(app->voice_target), target);
    app->voice = PAGER_VOICE_RECORDING;
    app->voice_at_ms = app->now_ms;
    app->voice_level = 0;
    app->voice_text[0] = '\0';
    app->screen = PAGER_SCR_VOICE;
    app->overlay = PAGER_OV_NONE;
}

// 结束语音界面，回到条目（条目已不存在则回首页）。
static void leave_voice(pager_app_t *app)
{
    app->voice = PAGER_VOICE_IDLE;
    if (pager_app_view_item(app) != NULL) {
        app->screen = PAGER_SCR_ITEM;
    } else {
        go_home(app);
    }
}

// 若当前在录音，放弃它（条目消失或断线时调用）。REC_DONE 到达后会补发 voice_cancel。
static void abandon_voice(pager_app_t *app, pager_actions_t *out)
{
    if (app->voice == PAGER_VOICE_RECORDING) {
        act(out, PAGER_ACT_REC_CANCEL, (int32_t)app->voice_seq);
    }
    app->voice = PAGER_VOICE_IDLE;
}

// ===========================================================================
// 提问作答
// ===========================================================================
static void question_advance(pager_app_t *app, pager_item_t *it)
{
    app->cursor = 0;
    app->scroll = 0;
    if (it->q_index + 1u < it->n_questions) {
        it->q_index++;
        return;
    }
    app->overlay = PAGER_OV_CONFIRM_SUBMIT;
    app->overlay_at_ms = app->now_ms;
}

static void send_decision(pager_app_t *app, pager_actions_t *out, pager_item_t *it,
                          pager_decision_t d)
{
    if (!online(app)) {
        toast(app, "未连接 Mac，无法发送", false);
        act(out, PAGER_ACT_CHIME, PAGER_CHIME_ERROR);
        return;
    }
    pager_action_t *a = act_json(out);
    if (a == NULL) return;
    size_t n = 0;
    switch (d) {
    case PAGER_DECISION_ALLOW: n = pager_build_approve(a->text, sizeof(a->text), it->id, true); break;
    case PAGER_DECISION_DENY: n = pager_build_approve(a->text, sizeof(a->text), it->id, false); break;
    case PAGER_DECISION_ANSWER: n = pager_build_answer(a->text, sizeof(a->text), it); break;
    case PAGER_DECISION_DECLINE: n = pager_build_decline(a->text, sizeof(a->text), it->id); break;
    default: break;
    }
    if (n == 0) {
        out->count--;
        toast(app, "消息过长，发送失败", false);
        return;
    }
    lock_item(app, it, d);
    app->overlay = PAGER_OV_NONE;
}

static const char *decision_done_text(uint8_t d)
{
    switch (d) {
    case PAGER_DECISION_ALLOW: return "已允许";
    case PAGER_DECISION_DENY: return "已拒绝";
    case PAGER_DECISION_ANSWER: return "已回答";
    case PAGER_DECISION_DECLINE: return "已拒绝回答";
    default: return "已处理";
    }
}

// ===========================================================================
// 按键
// ===========================================================================
static bool is_click(pager_key_event_t ev)
{
    return ev == PAGER_KEV_CLICK || ev == PAGER_KEV_DOUBLE;
}

static void key_home(pager_app_t *app, pager_actions_t *out, pager_key_t k, pager_key_event_t ev)
{
    (void)out;
    unsigned n = app->queue.count;
    int steps = ev == PAGER_KEV_DOUBLE ? 2 : 1;
    if (k == PAGER_KEY_UP && is_click(ev) && n > 0) {
        app->home_sel = (uint8_t)((app->home_sel + n * 2 - (unsigned)steps) % n);
    } else if (k == PAGER_KEY_DOWN && is_click(ev) && n > 0) {
        app->home_sel = (uint8_t)((app->home_sel + (unsigned)steps) % n);
    } else if (k == PAGER_KEY_OK && is_click(ev)) {
        pager_item_t *it = pager_queue_at(&app->queue, app->home_sel);
        if (it) {
            open_item(app, it->uid);
        } else if (!pager_app_paired(app)) {
            toast(app, "在 Mac 上运行 Alma 桥接进行配对", false);
        }
    } else if (k == PAGER_KEY_OK && ev == PAGER_KEV_LONG) {
        app->screen = PAGER_SCR_MENU;
        app->overlay = PAGER_OV_NONE;
        app->cursor = 0;
    }
}

static void key_approval(pager_app_t *app, pager_actions_t *out, pager_item_t *it,
                         pager_key_t k, pager_key_event_t ev)
{
    if (app->overlay == PAGER_OV_CONFIRM_ALLOW) {
        if (k == PAGER_KEY_OK && is_click(ev)) {
            // 打开浮层后的短时间内忽略 OK：连按两下不会直接批准。
            if (app->now_ms - app->overlay_at_ms < PAGER_CONFIRM_GUARD_MS) return;
            send_decision(app, out, it, PAGER_DECISION_ALLOW);
        } else if ((k == PAGER_KEY_DOWN || k == PAGER_KEY_UP) && is_click(ev)) {
            app->overlay = PAGER_OV_NONE;
        } else if (k == PAGER_KEY_DOWN && ev == PAGER_KEV_LONG) {
            go_home(app);
        }
        return;
    }
    if (k == PAGER_KEY_UP && is_click(ev)) {
        app->scroll++;   // 界面按内容高度取模，滚到底后回到顶部
        return;
    }
    if (k == PAGER_KEY_DOWN && ev == PAGER_KEV_LONG) {
        go_home(app);
        return;
    }
    if (it->locked && (is_click(ev))) {
        toast(app, "已发送，等待 Alma 确认", true);
        return;
    }
    if (k == PAGER_KEY_OK && is_click(ev)) {
        app->overlay = PAGER_OV_CONFIRM_ALLOW;
        app->overlay_at_ms = app->now_ms;
    } else if (k == PAGER_KEY_DOWN && ev == PAGER_KEV_CLICK) {
        // 拒绝是安全方向，一步完成；双击不算（避免误触叠加）。
        send_decision(app, out, it, PAGER_DECISION_DENY);
    }
}

static void key_question(pager_app_t *app, pager_actions_t *out, pager_item_t *it,
                         pager_key_t k, pager_key_event_t ev)
{
    if (app->overlay == PAGER_OV_CONFIRM_SUBMIT) {
        if (k == PAGER_KEY_OK && is_click(ev)) {
            if (app->now_ms - app->overlay_at_ms < PAGER_CONFIRM_GUARD_MS) return;
            send_decision(app, out, it, PAGER_DECISION_ANSWER);
        } else if (k == PAGER_KEY_DOWN && is_click(ev)) {
            app->overlay = PAGER_OV_NONE;   // 返回修改：从第一题开始复核，已选答案保留
            it->q_index = 0;
            app->cursor = 0;
        } else if (k == PAGER_KEY_DOWN && ev == PAGER_KEV_LONG) {
            go_home(app);
        }
        return;
    }
    if (k == PAGER_KEY_DOWN && ev == PAGER_KEV_LONG) {
        go_home(app);
        return;
    }
    pager_row_t rows[PAGER_MAX_OPTIONS + 3];
    unsigned n = pager_app_question_rows(it, it->q_index, rows, PAGER_MAX_OPTIONS + 3);
    if (n == 0) return;
    if (app->cursor >= n) app->cursor = 0;
    int steps = ev == PAGER_KEV_DOUBLE ? 2 : 1;
    if (k == PAGER_KEY_UP && is_click(ev)) {
        app->cursor = (uint8_t)((app->cursor + n * 2 - (unsigned)steps) % n);
        return;
    }
    if (k == PAGER_KEY_DOWN && is_click(ev)) {
        app->cursor = (uint8_t)((app->cursor + (unsigned)steps) % n);
        return;
    }
    const pager_question_t *q = &it->questions[it->q_index];
    if (k == PAGER_KEY_OK && ev == PAGER_KEV_LONG) {
        if (it->locked) {
            toast(app, "已发送，等待 Alma 确认", true);
        } else if (q->custom) {
            start_voice(app, out, false, it->id, it->q_index);
        } else {
            toast(app, "此问题只能从选项中选择", false);
        }
        return;
    }
    if (!(k == PAGER_KEY_OK && is_click(ev))) return;
    if (it->locked) {
        toast(app, "已发送，等待 Alma 确认", true);
        return;
    }
    pager_answer_t *a = &it->answers[it->q_index];
    const pager_row_t row = rows[app->cursor];
    switch (row.kind) {
    case PAGER_ROW_OPTION:
        if (q->multi) {
            a->sel_mask ^= (uint8_t)(1u << row.index);
            a->voice_seq = 0;
            a->answered = a->sel_mask != 0;
        } else {
            a->sel_mask = (uint8_t)(1u << row.index);
            a->voice_seq = 0;
            a->answered = true;
            question_advance(app, it);
        }
        break;
    case PAGER_ROW_VOICE:
        toast(app, "按住 OK 开始说话", true);
        break;
    case PAGER_ROW_NEXT:
        if (a->sel_mask == 0 && a->voice_seq == 0) {
            toast(app, "请至少选择一项", false);
        } else {
            a->answered = true;
            question_advance(app, it);
        }
        break;
    case PAGER_ROW_DECLINE:
        send_decision(app, out, it, PAGER_DECISION_DECLINE);
        break;
    }
}

static void key_done(pager_app_t *app, pager_actions_t *out, pager_item_t *it, pager_key_t k,
                     pager_key_event_t ev)
{
    if (k == PAGER_KEY_DOWN && ev == PAGER_KEV_LONG) {
        go_home(app);
    } else if (k == PAGER_KEY_UP && is_click(ev)) {
        if (app->scroll > 0) app->scroll--;
    } else if (k == PAGER_KEY_DOWN && is_click(ev)) {
        app->scroll++;   // 界面按内容高度钳位
    } else if (k == PAGER_KEY_OK && is_click(ev)) {
        history_add(app, it->err ? "已读错误" : "已读", it->title, !it->err);
        remove_item(app, it->uid);
    } else if (k == PAGER_KEY_OK && ev == PAGER_KEV_LONG) {
        start_voice(app, out, true, it->thread, 0);
    }
}

static void key_voice(pager_app_t *app, pager_actions_t *out, pager_key_t k, pager_key_event_t ev)
{
    switch (app->voice) {
    case PAGER_VOICE_RECORDING:
        // 只认 OK 抬起结束。三键共用一个 ADC 分压节点：按住 OK 时再按 DOWN 会被识别为
        // “OK 抬起 + DOWN 按下”，所以录音中不提供“按 DOWN 取消”，取消放在识别结果页。
        if (k == PAGER_KEY_OK && ev == PAGER_KEV_RELEASE) {
            act(out, PAGER_ACT_REC_STOP, (int32_t)app->voice_seq);
            app->voice = PAGER_VOICE_STOPPING;
            app->voice_at_ms = app->now_ms;
        }
        break;
    case PAGER_VOICE_WAIT_ASR:
        if (k == PAGER_KEY_DOWN && is_click(ev)) leave_voice(app);   // 放弃等待，迟到的结果按 seq 丢弃
        break;
    case PAGER_VOICE_REVIEW:
        if (k == PAGER_KEY_OK && is_click(ev)) {
            if (app->voice_thread_ctx) {
                pager_action_t *a = act_json(out);
                if (a && pager_build_voice_commit(a->text, sizeof(a->text), app->voice_seq)) {
                    app->voice = PAGER_VOICE_COMMITTING;
                    app->voice_at_ms = app->now_ms;
                } else if (a) {
                    out->count--;
                }
            } else {
                pager_item_t *it = pager_app_view_item(app);
                if (it && it->kind == PAGER_ITEM_QUESTION && app->voice_q < it->n_questions) {
                    pager_answer_t *ans = &it->answers[app->voice_q];
                    ans->voice_seq = app->voice_seq;
                    ans->sel_mask = 0;
                    ans->answered = true;
                    it->q_index = app->voice_q;
                    leave_voice(app);
                    question_advance(app, it);
                } else {
                    leave_voice(app);
                }
            }
        } else if (k == PAGER_KEY_DOWN && is_click(ev)) {
            leave_voice(app);
        } else if (k == PAGER_KEY_OK && ev == PAGER_KEV_LONG) {
            start_voice(app, out, app->voice_thread_ctx, app->voice_target, app->voice_q);
        }
        break;
    case PAGER_VOICE_ERROR:
        if (k == PAGER_KEY_OK && ev == PAGER_KEV_LONG) {
            start_voice(app, out, app->voice_thread_ctx, app->voice_target, app->voice_q);
        } else if (is_click(ev)) {
            leave_voice(app);
        }
        break;
    default:
        break;   // STOPPING / COMMITTING：等待结果，忽略按键
    }
}

static void key_menu(pager_app_t *app, pager_actions_t *out, pager_key_t k, pager_key_event_t ev)
{
    if (app->overlay == PAGER_OV_INFO) {
        if (is_click(ev) || ev == PAGER_KEV_LONG) app->overlay = PAGER_OV_NONE;
        return;
    }
    if (app->overlay == PAGER_OV_CONFIRM_FORGET) {
        if (k == PAGER_KEY_OK && is_click(ev)) {
            if (app->now_ms - app->overlay_at_ms < PAGER_CONFIRM_GUARD_MS) return;
            act(out, PAGER_ACT_FORGET_PAIRING, 0);
            abandon_voice(app, out);
            app->link.bonded = false;
            app->mac_name[0] = '\0';
            pager_queue_clear(&app->queue);
            app->home_sel = 0;
            go_home(app);
            toast(app, "已忘记配对，请在 Mac 上重新配对", true);
        } else if (is_click(ev)) {
            app->overlay = PAGER_OV_NONE;
        }
        return;
    }
    if (k == PAGER_KEY_DOWN && ev == PAGER_KEV_LONG) {
        go_home(app);
        return;
    }
    int steps = ev == PAGER_KEV_DOUBLE ? 2 : 1;
    if (k == PAGER_KEY_UP && is_click(ev)) {
        app->cursor = (uint8_t)((app->cursor + PAGER_MENU_COUNT * 2 - steps) % PAGER_MENU_COUNT);
    } else if (k == PAGER_KEY_DOWN && is_click(ev)) {
        app->cursor = (uint8_t)((app->cursor + steps) % PAGER_MENU_COUNT);
    } else if (k == PAGER_KEY_OK && is_click(ev)) {
        switch ((pager_menu_row_t)app->cursor) {
        case PAGER_MENU_VOLUME:
            app->volume = (uint8_t)((app->volume + 1) % PAGER_VOLUME_LEVELS);
            act(out, PAGER_ACT_SAVE_VOLUME, app->volume);
            if (app->volume > 0) act(out, PAGER_ACT_CHIME, PAGER_CHIME_SENT);   // 试听
            break;
        case PAGER_MENU_FORGET:
            app->overlay = PAGER_OV_CONFIRM_FORGET;
            app->overlay_at_ms = app->now_ms;
            break;
        case PAGER_MENU_INFO:
            app->overlay = PAGER_OV_INFO;
            app->overlay_at_ms = app->now_ms;
            break;
        default:
            go_home(app);
            break;
        }
    }
}

static void handle_key(pager_app_t *app, pager_actions_t *out, pager_key_t k, pager_key_event_t ev)
{
    // 1. 吞掉“唤醒按键”的整次按压。
    if (app->swallow_key >= 0) {
        if ((int)k == app->swallow_key && app->now_ms < app->swallow_until_ms) {
            if (ev == PAGER_KEV_CLICK || ev == PAGER_KEV_DOUBLE) {
                app->swallow_key = -1;
            } else if (ev == PAGER_KEV_LONG) {
                app->swallow_long = true;
            } else if (ev == PAGER_KEV_RELEASE && app->swallow_long) {
                app->swallow_key = -1;
            }
            return;
        }
        app->swallow_key = -1;   // 换了按键或超时：结束吞键
    }
    // 2. 熄屏时按下任意键只唤醒。
    if (ev == PAGER_KEV_PRESS && app->backlight == PAGER_BL_OFF) {
        app->swallow_key = (int8_t)k;
        app->swallow_long = false;
        app->swallow_until_ms = app->now_ms + PAGER_SWALLOW_MAX_MS;
        activity(app, out);
        out->render = true;
        return;
    }
    activity(app, out);
    if (ev == PAGER_KEV_PRESS) return;   // 业务只消费单击/长按/抬起
    out->render = true;

    switch (app->screen) {
    case PAGER_SCR_HOME:
        key_home(app, out, k, ev);
        break;
    case PAGER_SCR_PAIR:
        if (k == PAGER_KEY_OK && ev == PAGER_KEV_LONG) {
            app->screen = PAGER_SCR_MENU;
            app->cursor = 0;
        }
        break;
    case PAGER_SCR_ITEM: {
        pager_item_t *it = pager_app_view_item(app);
        if (it == NULL) {
            go_home(app);
            break;
        }
        if (it->kind == PAGER_ITEM_APPROVAL) key_approval(app, out, it, k, ev);
        else if (it->kind == PAGER_ITEM_QUESTION) key_question(app, out, it, k, ev);
        else key_done(app, out, it, k, ev);
        break;
    }
    case PAGER_SCR_VOICE:
        key_voice(app, out, k, ev);
        break;
    case PAGER_SCR_MENU:
        key_menu(app, out, k, ev);
        break;
    }
}

// ===========================================================================
// 桥接消息
// ===========================================================================
static bool can_auto_open(const pager_app_t *app)
{
    // 只在用户没有进行中的操作时自动切换，避免抢走正在作答/确认的界面。
    return app->screen == PAGER_SCR_HOME && app->overlay == PAGER_OV_NONE &&
           app->voice == PAGER_VOICE_IDLE;
}

static void handle_item(pager_app_t *app, pager_actions_t *out, pager_msg_t *m)
{
    pager_item_t *it = m->item;
    m->item = NULL;   // 所有权转移给队列
    pager_item_kind_t kind = it->kind;
    bool err = it->err;
    bool was_dark = app->backlight != PAGER_BL_FULL;
    uint32_t uid = 0;
    pager_queue_result_t r = pager_queue_push(&app->queue, it, &uid);
    if (r == PQ_DROPPED) {
        toast(app, "消息太多，部分请在 Mac 上处理", false);
        out->render = true;
        return;
    }
    if (r == PQ_ADDED) {
        activity(app, out);
        act(out, PAGER_ACT_CHIME, kind == PAGER_ITEM_DONE
                                      ? (err ? PAGER_CHIME_ERROR : PAGER_CHIME_DONE)
                                      : PAGER_CHIME_ALERT);
        app->home_sel = 0;
        bool actionable = kind != PAGER_ITEM_DONE;
        // 审批/提问优先：首页空闲或屏幕原本熄灭（且无进行中的操作）时直接打开。
        // 完成通知只在没有待决定条目时自动打开。
        if ((can_auto_open(app) || (was_dark && app->screen == PAGER_SCR_HOME)) &&
            (actionable || pager_queue_actionable(&app->queue) == 0)) {
            open_item(app, uid);
        }
    }
    out->render = true;
}

static void handle_msg(pager_app_t *app, pager_actions_t *out, pager_msg_t *m)
{
    switch (m->type) {
    case PM_WELCOME: {
        if (app->link.link < PAGER_LINK_CONNECTED) break;   // 迟到的 welcome（链路已断）：忽略
        copy_str(app->mac_name, sizeof(app->mac_name), m->name);
        app->link.link = PAGER_LINK_ONLINE;
        // 新会话：桥接会重发当前所有待处理请求，旧的待决定条目可能已在离线期间被处理。
        bool viewing_actionable = false;
        pager_item_t *v = pager_app_view_item(app);
        if (v && v->kind != PAGER_ITEM_DONE) viewing_actionable = true;
        pager_queue_clear_actionable(&app->queue);
        if (viewing_actionable || app->screen == PAGER_SCR_PAIR) {
            abandon_voice(app, out);
            go_home(app);
        }
        break;
    }
    case PM_STATUS:
        app->running = m->running;
        app->pending = m->pending;
        app->alma = m->alma;
        break;
    case PM_APPROVAL:
    case PM_QUESTION:
    case PM_DONE:
        if (m->item) handle_item(app, out, m);
        break;
    case PM_GONE: {
        int idx = pager_queue_find_id(&app->queue, m->id);
        if (idx >= 0) {
            pager_item_t *it = pager_queue_at(&app->queue, (unsigned)idx);
            bool viewing = it->uid == app->view_uid &&
                           (app->screen == PAGER_SCR_ITEM || app->screen == PAGER_SCR_VOICE);
            if (it->locked) {
                // 我们发出的决定已生效（桥接可能只发 gone 不发 result）。
                history_add(app, decision_done_text(it->decision), it->title, true);
            } else {
                history_add(app, "已在别处处理", it->title, true);
                if (viewing) toast(app, "该请求已在别处处理", true);
            }
            if (viewing && app->voice != PAGER_VOICE_IDLE && !app->voice_thread_ctx) {
                abandon_voice(app, out);
            }
            remove_item(app, it->uid);
        }
        break;
    }
    case PM_ASR:
        if (m->seq != app->voice_seq || app->voice_seq == 0) break;
        if (app->voice != PAGER_VOICE_WAIT_ASR && app->voice != PAGER_VOICE_STOPPING) break;
        if (m->ok && m->text[0] != '\0') {
            copy_str(app->voice_text, sizeof(app->voice_text), m->text);
            app->voice = PAGER_VOICE_REVIEW;
        } else {
            snprintf(app->voice_text, sizeof(app->voice_text), "%s",
                     m->ok ? "没有识别到内容" : (m->text[0] ? m->text : "识别失败"));
            app->voice = PAGER_VOICE_ERROR;
            act(out, PAGER_ACT_CHIME, PAGER_CHIME_ERROR);
        }
        app->voice_at_ms = app->now_ms;
        activity(app, out);
        break;
    case PM_RESULT: {
        // 1) 语音回复的提交结果（ref 为 seq 的十进制字符串）
        char seq_ref[16];
        snprintf(seq_ref, sizeof(seq_ref), "%lu", (unsigned long)app->voice_seq);
        if (app->voice == PAGER_VOICE_COMMITTING && strcmp(m->id, seq_ref) == 0) {
            if (m->ok) {
                pager_item_t *it = pager_app_view_item(app);
                app->voice = PAGER_VOICE_IDLE;
                toast(app, "已发送到 Alma", true);
                act(out, PAGER_ACT_CHIME, PAGER_CHIME_SENT);
                if (it) {
                    history_add(app, "已回复", it->title, true);
                    app->screen = PAGER_SCR_ITEM;
                    remove_item(app, it->uid);   // 回复后该完成通知视为已处理
                } else {
                    go_home(app);
                }
            } else {
                join_text(app->voice_text, sizeof(app->voice_text), "发送失败：",
                          m->text[0] ? m->text : "未知错误");
                app->voice = PAGER_VOICE_ERROR;
                act(out, PAGER_ACT_CHIME, PAGER_CHIME_ERROR);
            }
            break;
        }
        // 2) 审批/提问决定的结果
        int idx = pager_queue_find_id(&app->queue, m->id);
        if (idx < 0) break;
        pager_item_t *it = pager_queue_at(&app->queue, (unsigned)idx);
        if (!it->locked) break;   // 没有在途决定：忽略
        if (m->ok) {
            const char *txt = decision_done_text(it->decision);
            toast(app, txt, true);
            history_add(app, txt, it->title, it->decision != PAGER_DECISION_DENY);
            act(out, PAGER_ACT_CHIME, PAGER_CHIME_SENT);
            remove_item(app, it->uid);
        } else {
            it->locked = false;
            it->decision = PAGER_DECISION_NONE;
            char msg[sizeof(app->toast)];
            join_text(msg, sizeof(msg), "失败：", m->text[0] ? m->text : "未知错误");
            toast(app, msg, false);
            act(out, PAGER_ACT_CHIME, PAGER_CHIME_ERROR);
        }
        break;
    }
    default:
        break;   // PONG / UNKNOWN / INVALID
    }
    out->render = true;
}

// ===========================================================================
// 节拍
// ===========================================================================
static void handle_tick(pager_app_t *app, pager_actions_t *out)
{
    // 提示条过期
    if (app->toast[0] && app->now_ms >= app->toast_until_ms) {
        app->toast[0] = '\0';
        out->render = true;
    }
    // 确认浮层超时
    if ((app->overlay == PAGER_OV_CONFIRM_ALLOW || app->overlay == PAGER_OV_CONFIRM_FORGET) &&
        app->now_ms - app->overlay_at_ms > PAGER_CONFIRM_TIMEOUT_MS) {
        app->overlay = PAGER_OV_NONE;
        out->render = true;
    }
    // 在途决定超时：解锁允许重试
    for (unsigned i = 0; i < app->queue.count; ++i) {
        pager_item_t *it = pager_queue_at(&app->queue, i);
        if (it->locked && app->now_ms - it->locked_at_ms > PAGER_RESULT_TIMEOUT_MS) {
            it->locked = false;
            it->decision = PAGER_DECISION_NONE;
            if (it->uid == app->view_uid) toast(app, "未收到确认，可重试", false);
            out->render = true;
        }
    }
    // 语音阶段超时
    uint32_t in_phase = app->now_ms - app->voice_at_ms;
    if (app->voice == PAGER_VOICE_RECORDING && in_phase >= PAGER_VOICE_MAX_MS) {
        act(out, PAGER_ACT_REC_STOP, (int32_t)app->voice_seq);   // 音频任务自身也有 30 s 上限
        app->voice = PAGER_VOICE_STOPPING;
        app->voice_at_ms = app->now_ms;
        out->render = true;
    } else if (app->voice == PAGER_VOICE_STOPPING && in_phase > 5000) {
        // 音频任务迟迟没有上报（异常）：放弃本次录音。
        snprintf(app->voice_text, sizeof(app->voice_text), "%s", "录音未正常结束");
        app->voice = PAGER_VOICE_ERROR;
        app->voice_at_ms = app->now_ms;
        out->render = true;
    } else if ((app->voice == PAGER_VOICE_WAIT_ASR || app->voice == PAGER_VOICE_COMMITTING) &&
               in_phase > PAGER_ASR_TIMEOUT_MS) {
        snprintf(app->voice_text, sizeof(app->voice_text), "%s",
                 app->voice == PAGER_VOICE_WAIT_ASR ? "识别超时" : "发送超时，请重试");
        app->voice = PAGER_VOICE_ERROR;
        app->voice_at_ms = app->now_ms;
        act(out, PAGER_ACT_CHIME, PAGER_CHIME_ERROR);
        out->render = true;
    }
    if (app->screen == PAGER_SCR_VOICE && app->voice == PAGER_VOICE_RECORDING) {
        out->render = true;   // 计时与音量条
    }
    // 背光：录音/等待结果期间视为活动，保持常亮。
    if (app->voice != PAGER_VOICE_IDLE && app->voice != PAGER_VOICE_REVIEW &&
        app->voice != PAGER_VOICE_ERROR) {
        app->last_activity_ms = app->now_ms;
    }
    uint32_t idle = app->now_ms - app->last_activity_ms;
    uint8_t want = idle < PAGER_DIM_AFTER_MS ? PAGER_BL_FULL
                 : idle < PAGER_OFF_AFTER_MS ? PAGER_BL_DIM
                                             : PAGER_BL_OFF;
    if (want != app->backlight) {
        app->backlight = want;
        act(out, PAGER_ACT_BACKLIGHT, want);
        if (want == PAGER_BL_OFF) {
            // 熄屏时关闭临时浮层，下次点亮回到干净状态（不取消进行中的条目）。
            if (app->overlay == PAGER_OV_CONFIRM_ALLOW || app->overlay == PAGER_OV_INFO) {
                app->overlay = PAGER_OV_NONE;
            }
            out->render = true;
        }
    }
}

// ===========================================================================
// 入口
// ===========================================================================
bool pager_app_paired(const pager_app_t *app)
{
    return app->link.bonded;
}

void pager_app_init(pager_app_t *app, const char *device_id, const char *fw,
                    const char *ble_name, const char *ble_addr, uint8_t volume,
                    uint32_t seq_seed, uint32_t now_ms)
{
    memset(app, 0, sizeof(*app));
    copy_str(app->device_id, sizeof(app->device_id), device_id);
    copy_str(app->fw, sizeof(app->fw), fw);
    copy_str(app->ble_name, sizeof(app->ble_name), ble_name);
    copy_str(app->ble_addr, sizeof(app->ble_addr), ble_addr);
    app->volume = volume < PAGER_VOLUME_LEVELS ? volume : 2;
    app->battery = -1;
    app->link.link = PAGER_LINK_OFF;
    app->screen = PAGER_SCR_HOME;
    app->backlight = PAGER_BL_FULL;
    app->last_activity_ms = now_ms;
    app->now_ms = now_ms;
    app->swallow_key = -1;
    app->voice_next_seq = seq_seed ? seq_seed : 1;
    pager_queue_init(&app->queue);
}

void pager_app_deinit(pager_app_t *app)
{
    pager_queue_clear(&app->queue);
}

void pager_app_handle(pager_app_t *app, const pager_event_t *ev, pager_actions_t *out)
{
    out->count = 0;
    out->render = false;
    if (ev == NULL) return;
    // 时钟只前进：事件可能来自不同任务，时间戳略有乱序时取最大值。
    if ((int32_t)(ev->now_ms - app->now_ms) > 0) app->now_ms = ev->now_ms;

    switch (ev->type) {
    case PAGER_EV_KEY:
        handle_key(app, out, ev->u.key.key, ev->u.key.ev);
        break;
    case PAGER_EV_TICK:
        handle_tick(app, out);
        break;
    case PAGER_EV_LINK: {
        pager_link_t before = app->link.link;
        pager_link_info_t in = ev->u.link;
        // ONLINE 只由 welcome 设置：链路层重复报告“已连接”时保持 ONLINE。
        if (in.link == PAGER_LINK_CONNECTED && before == PAGER_LINK_ONLINE) in.link = PAGER_LINK_ONLINE;
        if (in.link == PAGER_LINK_ONLINE && before < PAGER_LINK_CONNECTED) in.link = PAGER_LINK_CONNECTED;
        app->link = in;
        if (before == PAGER_LINK_ONLINE && app->link.link != PAGER_LINK_ONLINE) {
            // 断线：正在进行的语音无法完成。
            if (app->voice != PAGER_VOICE_IDLE && app->voice != PAGER_VOICE_REVIEW) {
                abandon_voice(app, out);
                snprintf(app->voice_text, sizeof(app->voice_text), "%s", "与 Mac 的连接已断开");
                app->voice = PAGER_VOICE_ERROR;
                app->voice_at_ms = app->now_ms;
            }
            app->alma = false;
        }
        if (app->link.link == PAGER_LINK_PAIRING) {
            // Mac 发起配对：唤醒屏幕并显示配对码（录音等进行中的操作不会发生：未配对无法在线）。
            if (before != PAGER_LINK_PAIRING) {
                activity(app, out);
                act(out, PAGER_ACT_CHIME, PAGER_CHIME_ALERT);
            }
            app->screen = PAGER_SCR_PAIR;
            app->overlay = PAGER_OV_NONE;
        } else if (before == PAGER_LINK_PAIRING) {
            if (app->screen == PAGER_SCR_PAIR) go_home(app);
            if (app->link.link >= PAGER_LINK_CONNECTED && app->link.bonded) {
                toast(app, "配对成功", true);
                act(out, PAGER_ACT_CHIME, PAGER_CHIME_SENT);
            } else {
                toast(app, "配对未完成", false);
                act(out, PAGER_ACT_CHIME, PAGER_CHIME_ERROR);
            }
        }
        out->render = true;
        break;
    }
    case PAGER_EV_MSG:
        if (ev->u.msg) {
            handle_msg(app, out, ev->u.msg);
            pager_msg_release(ev->u.msg);
        }
        break;
    case PAGER_EV_REC_DONE: {
        if (ev->u.rec.seq != app->voice_seq || app->voice_seq == 0) break;
        act(out, PAGER_ACT_LINK_FAST, 0);
        bool active = app->voice == PAGER_VOICE_RECORDING || app->voice == PAGER_VOICE_STOPPING;
        pager_action_t *a = NULL;
        if (!active || ev->u.rec.result != PAGER_REC_ENDED ||
            ev->u.rec.duration_ms < PAGER_VOICE_MIN_MS) {
            // 被放弃、取消、失败或太短：告诉桥接丢弃这段音频。
            if (online(app)) {
                a = act_json(out);
                if (a && pager_build_voice_cancel(a->text, sizeof(a->text), ev->u.rec.seq) == 0) {
                    out->count--;
                }
            }
            if (active) {
                if (ev->u.rec.result == PAGER_REC_FAILED) {
                    snprintf(app->voice_text, sizeof(app->voice_text), "%s", "录音或上传失败");
                    app->voice = PAGER_VOICE_ERROR;
                    app->voice_at_ms = app->now_ms;
                } else {
                    leave_voice(app);
                    toast(app, "说话时间太短，请按住 OK 说话", false);
                }
            }
        } else {
            a = act_json(out);
            if (a && pager_build_voice_end(a->text, sizeof(a->text), ev->u.rec.seq) == 0) {
                out->count--;
            }
            app->voice = PAGER_VOICE_WAIT_ASR;
            app->voice_at_ms = app->now_ms;
        }
        out->render = true;
        break;
    }
    case PAGER_EV_REC_LEVEL:
        app->voice_level = ev->u.level < 0 ? 0 : ev->u.level > 100 ? 100 : ev->u.level;
        break;
    case PAGER_EV_BATTERY:
        if (ev->u.battery != app->battery) {
            app->battery = ev->u.battery;
            out->render = true;
        }
        break;
    }
}
