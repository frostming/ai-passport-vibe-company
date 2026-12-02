// main/pager_ui.c —— Alma 传呼机界面实现。详见 pager_ui.h。
//
// 结构：常驻骨架（状态条、提示栏、提示条）+ 每次重绘重建的内容区与浮层。
// 内容区对象数量很少（< 40），每次按键/状态变化整体重建，逻辑简单且不会遗留悬挂指针；
// 录音界面的音量刷新频率由应用任务节流（约 10 Hz）。
//
// 字体规则（见 pager_fonts.h）：任何来自网络的动态文本只能用 pager_font_body()；
// pager_font_title() 只用于本文件中的固定文案。tests/test_pager_fonts.py 会核对所有
// 固定文案的字符都在两个字体子集中。
#include "pager_ui.h"

#include <stdio.h>
#include <string.h>

#include "bsp_pins.h"
#include "esp_system.h"
#include "lvgl.h"

#include "pager_fonts.h"

// ---- 调色板 ----
#define C_BG        0x0E1116   // 背景
#define C_CARD      0x1A1F27   // 卡片
#define C_CARD_HI   0x252D3A   // 选中行
#define C_LINE      0x2B313B   // 分隔线/描边
#define C_TEXT      0xE8EAED   // 主文字
#define C_DIM       0x9AA0A6   // 次文字
#define C_FAINT     0x5F6670   // 弱提示
#define C_AMBER     0xF5A524   // 审批
#define C_BLUE      0x7C8CFF   // 提问 / 品牌
#define C_GREEN     0x34C77B   // 完成 / 在线
#define C_RED       0xFF5A5F   // 错误 / 录音
#define C_DARK_TXT  0x0E1116   // 彩色胶囊上的深色文字

// ---- 布局（像素）----
#define W           BSP_LCD_W
#define H           BSP_LCD_H
#define PAD         16          // 左右内边距（四角圆角遮罩约 30 px，内容避开最外圈）
#define STATUS_Y    8
#define BODY_Y      36          // 内容区顶部
#define HINT_H      40          // 底部两行提示
#define HINT_Y      (H - HINT_H - 4)
#define BODY_H      (HINT_Y - BODY_Y - 2)
#define SCROLL_STEP 60          // 详情每次滚动的像素

static lv_obj_t *s_scr;
static lv_obj_t *s_status_dot;
static lv_obj_t *s_status_text;
static lv_obj_t *s_battery;
static lv_obj_t *s_body;
static lv_obj_t *s_hint1;
static lv_obj_t *s_hint2;
static lv_obj_t *s_toast;
static lv_obj_t *s_overlay;

// ===========================================================================
// 基础构件
// ===========================================================================
static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, int radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

// 创建标签。w>0 时固定宽度并按 mode 换行/省略；w<=0 时宽度随内容。
// LVGL 的 DOTS 模式在高度为 LV_SIZE_CONTENT 时会折行撑高而不会加省略号，
// 因此限定为单行字体高度（line_height），避免长文本换行与下方条目重叠。
static lv_obj_t *text(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *s,
                      int x, int y, int w, lv_label_long_mode_t mode)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_line_space(l, 2, 0);
    lv_label_set_long_mode(l, mode);
    if (w > 0) lv_obj_set_width(l, w);
    if (mode == LV_LABEL_LONG_MODE_DOTS) lv_obj_set_height(l, lv_font_get_line_height(font));
    lv_label_set_text(l, s ? s : "");
    lv_obj_set_pos(l, x, y);
    return l;
}

#define BODY_FONT  pager_font_body()
#define TITLE_FONT pager_font_title()
#define WRAP       LV_LABEL_LONG_MODE_WRAP
#define DOTS       LV_LABEL_LONG_MODE_DOTS

// 彩色胶囊标签（条目类型、状态）。
static lv_obj_t *pill(lv_obj_t *parent, int x, int y, uint32_t bg, uint32_t fg, const char *s)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, LV_SIZE_CONTENT, 24);
    lv_obj_set_style_bg_color(p, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(p, 12, 0);
    lv_obj_set_style_pad_hor(p, 10, 0);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *l = text(p, BODY_FONT, fg, s, 0, 0, 0, WRAP);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    return p;
}

// 可滚动的文字卡片。返回容器；内部标签宽度自动换行。
static lv_obj_t *scroll_card(lv_obj_t *parent, int y, int h, const char *s, uint32_t color)
{
    lv_obj_t *c = box(parent, PAD, y, W - 2 * PAD, h, C_CARD, 12);
    lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(c, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(c, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_pad_all(c, 10, 0);
    text(c, BODY_FONT, color, s, 0, 0, W - 2 * PAD - 20, WRAP);
    return c;
}

// 按步数滚动卡片。wrap=true 时到底后回到顶部（审批详情，只有 UP 一个滚动键）；
// 否则钳位在末尾。会回写 *steps 使其保持在有效范围内。
static void apply_scroll(lv_obj_t *card, int16_t *steps, bool wrap)
{
    lv_obj_update_layout(card);
    int32_t max = lv_obj_get_scroll_bottom(card) + lv_obj_get_scroll_y(card);
    if (max < 0) max = 0;
    int positions = (int)((max + SCROLL_STEP - 1) / SCROLL_STEP) + 1;
    if (*steps < 0) *steps = 0;
    if (*steps >= positions) *steps = wrap ? (int16_t)(*steps % positions) : (int16_t)(positions - 1);
    int32_t y = (int32_t)*steps * SCROLL_STEP;
    if (y > max) y = max;
    lv_obj_scroll_to_y(card, y, LV_ANIM_OFF);
}

// ===========================================================================
// 状态条 / 提示栏 / 提示条
// ===========================================================================
// 状态条文案：未配对 / 等待连接 / 已连接 <Mac 名称> / Alma 离线（以及启动、配对、握手中间态）。
// 缓冲按“前缀 + 已清洗的 Mac 名称（≤32 码点 = 128 字节）”取整，snprintf 不会截断。
static void render_status(const pager_app_t *app)
{
    char buf[160];
    uint32_t dot = C_FAINT;
    switch (app->link.link) {
    case PAGER_LINK_OFF:
        snprintf(buf, sizeof(buf), "%s", "蓝牙启动中");
        break;
    case PAGER_LINK_ADVERTISING:
        snprintf(buf, sizeof(buf), "%s", app->link.bonded ? "等待连接" : "未配对");
        dot = app->link.bonded ? C_AMBER : C_FAINT;
        break;
    case PAGER_LINK_PAIRING:
        snprintf(buf, sizeof(buf), "%s", "配对中");
        dot = C_BLUE;
        break;
    case PAGER_LINK_CONNECTED:
        snprintf(buf, sizeof(buf), "%s", "等待 Mac 响应");
        dot = C_BLUE;
        break;
    case PAGER_LINK_ONLINE:
        if (app->alma) {
            snprintf(buf, sizeof(buf), "已连接 %s", app->mac_name[0] ? app->mac_name : "Mac");
            dot = C_GREEN;
        } else {
            snprintf(buf, sizeof(buf), "%s", "Alma 离线");
            dot = C_AMBER;
        }
        break;
    default:
        buf[0] = '\0';
        break;
    }
    lv_obj_set_style_bg_color(s_status_dot, lv_color_hex(dot), 0);
    lv_label_set_text(s_status_text, buf);

    const char *sym = LV_SYMBOL_BATTERY_EMPTY;
    if (app->battery >= 85) sym = LV_SYMBOL_BATTERY_FULL;
    else if (app->battery >= 60) sym = LV_SYMBOL_BATTERY_3;
    else if (app->battery >= 35) sym = LV_SYMBOL_BATTERY_2;
    else if (app->battery >= 10) sym = LV_SYMBOL_BATTERY_1;
    if (app->battery < 0) {
        snprintf(buf, sizeof(buf), "%s --", LV_SYMBOL_BATTERY_EMPTY);
    } else {
        snprintf(buf, sizeof(buf), "%s %d%%", sym, app->battery);
    }
    lv_label_set_text(s_battery, buf);
    lv_obj_set_style_text_color(s_battery,
                                lv_color_hex(app->battery >= 0 && app->battery < 15 ? C_RED : C_DIM), 0);
    lv_obj_align(s_battery, LV_ALIGN_TOP_RIGHT, -22, STATUS_Y);
}

static void hints(const char *line1, const char *line2)
{
    lv_label_set_text(s_hint1, line1 ? line1 : "");
    lv_label_set_text(s_hint2, line2 ? line2 : "");
}

static void render_toast(const pager_app_t *app)
{
    if (app->toast[0] == '\0') {
        lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(s_toast, lv_color_hex(app->toast_ok ? 0x173326 : 0x3A1D21), 0);
    lv_obj_t *l = lv_obj_get_child(s_toast, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(app->toast_ok ? 0x7EE2A8 : 0xFF9EA1), 0);
    lv_label_set_text(l, app->toast);
    lv_obj_move_foreground(s_toast);
}

// ===========================================================================
// 各页面
// ===========================================================================
static const char *kind_tag(const pager_item_t *it)
{
    if (it->kind == PAGER_ITEM_APPROVAL) return "审批";
    if (it->kind == PAGER_ITEM_QUESTION) return "提问";
    return it->err ? "错误" : "完成";
}

static uint32_t kind_color(const pager_item_t *it)
{
    if (it->kind == PAGER_ITEM_APPROVAL) return C_AMBER;
    if (it->kind == PAGER_ITEM_QUESTION) return C_BLUE;
    return it->err ? C_RED : C_GREEN;
}

static void render_connection_card(const pager_app_t *app, int y)
{
    const char *head = "正在连接";
    const char *body = "稍候片刻，设备会自动重试。";
    switch (app->link.link) {
    case PAGER_LINK_OFF:
        head = "蓝牙启动中";
        body = "如果长时间停留在此，请重启设备。";
        break;
    case PAGER_LINK_ADVERTISING:
        if (app->link.bonded) {
            head = "等待 Mac 连接";
            body = "在 Mac 的终端里运行 Alma 桥接，它会自动连接已配对的设备。";
        } else {
            head = "尚未配对";
            body = "在 Mac 的终端里运行 Alma 桥接。Mac 弹出配对请求时，输入本机屏幕上显示的配对码。";
        }
        break;
    case PAGER_LINK_PAIRING:
        head = "配对中";
        break;
    case PAGER_LINK_CONNECTED:
        head = "等待 Mac 响应";
        body = "新设备需要在 Mac 的桥接终端里确认（输入 y）。";
        break;
    case PAGER_LINK_ONLINE:
        head = "已连接";
        break;
    }
    lv_obj_t *card = box(s_body, PAD, y, W - 2 * PAD, BODY_H - y - 4, C_CARD, 14);
    lv_obj_set_style_pad_all(card, 12, 0);
    text(card, TITLE_FONT, C_TEXT, head, 0, 0, W - 2 * PAD - 24, DOTS);
    lv_obj_t *b = text(card, BODY_FONT, C_DIM, body, 0, 34, W - 2 * PAD - 24, WRAP);
    (void)b;
    lv_obj_t *d = text(card, BODY_FONT, C_FAINT, app->ble_name, 0, 0, 0, WRAP);
    lv_obj_align(d, LV_ALIGN_BOTTOM_LEFT, 0, 0);
}

static void render_home(pager_app_t *app)
{
    text(s_body, TITLE_FONT, C_TEXT, "Alma 传呼机", PAD, 2, 0, WRAP);
    // 三个统计小卡片：Alma 状态 / 运行中会话数 / Mac 端待处理数（宽 (240-32-12)/3 ≈ 65 px）
    const int cw = (W - 2 * PAD - 12) / 3;
    const char *labels[3] = { "Alma", "运行中", "待处理" };
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *c = box(s_body, PAD + i * (cw + 6), 36, cw, 50, C_CARD, 12);
        lv_obj_t *l = text(c, BODY_FONT, C_DIM, labels[i], 0, 4, 0, WRAP);
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 4);
        lv_obj_t *v;
        if (i == 0) {
            v = text(c, BODY_FONT, app->alma ? C_GREEN : C_FAINT, app->alma ? "在线" : "离线", 0, 0, 0, WRAP);
        } else {
            char num[8];
            int value = i == 1 ? app->running : app->pending;
            snprintf(num, sizeof(num), "%d", value);
            v = text(c, TITLE_FONT, i == 2 && value > 0 ? C_AMBER : C_TEXT, num, 0, 0, 0, WRAP);
        }
        lv_obj_align(v, LV_ALIGN_BOTTOM_MID, 0, -3);
    }

    const int list_y = 96;
    if (app->queue.count == 0 && app->link.link != PAGER_LINK_ONLINE) {
        render_connection_card(app, list_y);
        hints("长按OK 菜单", NULL);
        return;
    }
    if (app->queue.count == 0) {
        text(s_body, BODY_FONT, C_DIM, "暂无待处理事项", PAD, list_y, 0, WRAP);
        int y = list_y + 30;
        if (app->history_count) text(s_body, BODY_FONT, C_FAINT, "最近", PAD, y - 2, 0, WRAP);
        for (unsigned i = 0; i < app->history_count; ++i) {
            y += 24;
            text(s_body, BODY_FONT, app->history[i].ok ? C_GREEN : C_RED,
                 app->history[i].ok ? "√" : "×", PAD, y, 0, WRAP);
            text(s_body, BODY_FONT, C_DIM, app->history[i].text, PAD + 20, y, W - 2 * PAD - 20, DOTS);
        }
        hints(NULL, "长按OK 菜单");
        return;
    }
    // 条目列表：可滚动容器，选中行滚入视野。
    lv_obj_t *list = box(s_body, 0, list_y, W, BODY_H - list_y, C_BG, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_t *selected = NULL;
    for (unsigned i = 0; i < app->queue.count; ++i) {
        const pager_item_t *it = pager_queue_at(&app->queue, i);
        bool sel = i == app->home_sel;
        lv_obj_t *row = box(list, PAD, (int)i * 40, W - 2 * PAD, 36, sel ? C_CARD_HI : C_CARD, 10);
        if (sel) {
            lv_obj_set_style_border_color(row, lv_color_hex(kind_color(it)), 0);
            lv_obj_set_style_border_width(row, 2, 0);
            selected = row;
        }
        box(row, 0, 0, 5, 36, kind_color(it), 3);
        text(row, BODY_FONT, kind_color(it), kind_tag(it), 12, 8, 0, WRAP);
        text(row, BODY_FONT, C_TEXT, it->title, 52, 8, W - 2 * PAD - 60, DOTS);
        if (it->locked) text(row, BODY_FONT, C_FAINT, "…", W - 2 * PAD - 18, 8, 0, WRAP);
    }
    if (selected) lv_obj_scroll_to_view(selected, LV_ANIM_OFF);
    hints("▲▼ 选择   OK 查看", "长按OK 菜单");
}

static void render_pair(const pager_app_t *app)
{
    text(s_body, TITLE_FONT, C_TEXT, "蓝牙配对", PAD, 6, 0, WRAP);
    lv_obj_t *card = box(s_body, PAD, 44, W - 2 * PAD, 96, C_CARD, 14);
    lv_obj_set_style_border_color(card, lv_color_hex(C_BLUE), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    // 6 位配对码（含前导 0），分两组 123 456 显示，便于核对。
    unsigned pk = (unsigned)(app->link.passkey % 1000000u);
    char code[16];
    snprintf(code, sizeof(code), "%03u %03u", pk / 1000u, pk % 1000u);
    lv_obj_t *n = text(card, pager_font_number(), C_TEXT, code, 0, 0, 0, WRAP);
    lv_obj_center(n);
    text(s_body, BODY_FONT, C_DIM, "在 Mac 弹窗中输入此配对码", PAD, 152, W - 2 * PAD, WRAP);
    text(s_body, BODY_FONT, C_FAINT, app->ble_name, PAD, 204, 0, WRAP);
    hints("等待 Mac 输入…", "长按OK 菜单");
}

// 条目页公共头部：类型胶囊 + 序号 + 会话标题。返回标题之后的 y。
static int item_header(const pager_app_t *app, const pager_item_t *it, const char *label)
{
    pill(s_body, PAD, 2, kind_color(it), C_DARK_TXT, label);
    char pos[16];
    snprintf(pos, sizeof(pos), "%u/%u", pager_app_view_pos(app), (unsigned)app->queue.count);
    lv_obj_t *p = text(s_body, BODY_FONT, C_DIM, pos, 0, 6, 0, WRAP);
    lv_obj_align(p, LV_ALIGN_TOP_RIGHT, -PAD - 4, 6);
    lv_obj_t *t = text(s_body, BODY_FONT, C_TEXT, it->title, PAD, 32, W - 2 * PAD, DOTS);
    lv_obj_set_height(t, 20);
    return 56;
}

static void render_approval(pager_app_t *app, pager_item_t *it)
{
    int y = item_header(app, it, "工具审批");
    char tool[PAGER_BYTES(PAGER_TOOL_CP) + 16];
    snprintf(tool, sizeof(tool), "工具 · %s", it->tool[0] ? it->tool : "未知");
    text(s_body, BODY_FONT, C_AMBER, tool, PAD, y, W - 2 * PAD, DOTS);
    y += 26;
    int h = BODY_H - y - (it->locked ? 30 : 2);
    lv_obj_t *card = scroll_card(s_body, y, h, it->body[0] ? it->body : "（无详情）", C_TEXT);
    apply_scroll(card, &app->scroll, true);
    if (it->locked) {
        text(s_body, BODY_FONT, C_BLUE,
             it->decision == PAGER_DECISION_DENY ? "已发送“拒绝”，等待 Alma 确认…"
                                                 : "已发送“允许一次”，等待 Alma 确认…",
             PAD, BODY_H - 24, W - 2 * PAD, DOTS);
        hints("▲ 滚动详情", "长按▼ 返回");
    } else {
        hints("OK 允许一次  ▼ 拒绝  ▲ 滚动", "长按▼ 返回");
    }
}

static void render_question(pager_app_t *app, pager_item_t *it)
{
    int y = item_header(app, it, "Alma 提问");
    const unsigned qi = it->q_index < it->n_questions ? it->q_index : 0;
    const pager_question_t *q = &it->questions[qi];
    char head[PAGER_BYTES(PAGER_HEADER_CP) + 32];
    if (q->header[0]) {
        snprintf(head, sizeof(head), "问题 %u/%u · %s%s", qi + 1, (unsigned)it->n_questions,
                 q->header, q->multi ? " · 多选" : "");
    } else {
        snprintf(head, sizeof(head), "问题 %u/%u%s", qi + 1, (unsigned)it->n_questions,
                 q->multi ? " · 多选" : "");
    }
    text(s_body, BODY_FONT, C_BLUE, head, PAD, y, W - 2 * PAD, DOTS);
    y += 24;

    // 题干 + 选项放在同一个滚动容器里，光标行自动滚入视野。
    lv_obj_t *list = box(s_body, 0, y, W, BODY_H - y, C_BG, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 6, 0);
    lv_obj_set_style_pad_hor(list, PAD, 0);
    lv_obj_set_style_pad_bottom(list, 4, 0);
    lv_obj_t *qt = text(list, BODY_FONT, C_TEXT, q->text, 0, 0, W - 2 * PAD, WRAP);
    (void)qt;
    const pager_answer_t *ans = &it->answers[qi];
    if (ans->voice_seq) {
        text(list, BODY_FONT, C_GREEN, "已用语音回答（可重新选择）", 0, 0, W - 2 * PAD, WRAP);
    }

    pager_row_t rows[PAGER_MAX_OPTIONS + 3];
    unsigned n = pager_app_question_rows(it, qi, rows, PAGER_MAX_OPTIONS + 3);
    if (app->cursor >= n) app->cursor = 0;
    lv_obj_t *cursor_row = NULL;
    for (unsigned r = 0; r < n; ++r) {
        bool sel = r == app->cursor;
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, W - 2 * PAD, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(row, lv_color_hex(sel ? C_CARD_HI : C_CARD), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_ver(row, 6, 0);
        lv_obj_set_style_pad_hor(row, 8, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        if (sel) {
            lv_obj_set_style_border_color(row, lv_color_hex(C_BLUE), 0);
            lv_obj_set_style_border_width(row, 2, 0);
            cursor_row = row;
        }
        char label[PAGER_BYTES(PAGER_LABEL_CP) + 16];
        uint32_t color = C_TEXT;
        switch (rows[r].kind) {
        case PAGER_ROW_OPTION: {
            bool on = (ans->sel_mask >> rows[r].index) & 1u;
            const char *mark = q->multi ? (on ? "■" : "□") : (on ? "●" : "○");
            snprintf(label, sizeof(label), "%s %s", mark, q->opts[rows[r].index]);
            break;
        }
        case PAGER_ROW_VOICE:
            snprintf(label, sizeof(label), "◎ 语音回答（按住 OK）");
            color = C_GREEN;
            break;
        case PAGER_ROW_NEXT:
            snprintf(label, sizeof(label), "%s", qi + 1u < it->n_questions ? "→ 下一题" : "→ 完成作答");
            color = C_BLUE;
            break;
        case PAGER_ROW_DECLINE:
            snprintf(label, sizeof(label), "× 拒绝回答");
            color = C_RED;
            break;
        }
        text(row, BODY_FONT, color, label, 0, 0, W - 2 * PAD - 20, WRAP);
    }
    if (cursor_row) {
        lv_obj_update_layout(list);
        // 光标在第一行时让题干也可见；否则把光标行滚入视野。
        if (app->cursor == 0) lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
        else lv_obj_scroll_to_view(cursor_row, LV_ANIM_OFF);
    }
    if (it->locked) {
        hints("已发送，等待 Alma 确认…", "长按▼ 返回");
    } else if (q->custom) {
        hints("▲▼ 选择   OK 确定", "长按OK 说话  长按▼ 返回");
    } else {
        hints("▲▼ 选择   OK 确定", "长按▼ 返回");
    }
}

static void render_done(pager_app_t *app, pager_item_t *it)
{
    int y = item_header(app, it, it->err ? "出错了" : "已完成");
    lv_obj_t *card = scroll_card(s_body, y + 2, BODY_H - y - 4,
                                 it->body[0] ? it->body : "（无摘要）", C_TEXT);
    apply_scroll(card, &app->scroll, false);
    hints("OK 已读   ▲▼ 滚动", "长按OK 语音回复  长按▼ 返回");
}

static void render_voice(pager_app_t *app)
{
    pager_item_t *it = pager_app_view_item(app);
    pill(s_body, PAD, 2, app->voice_thread_ctx ? C_GREEN : C_BLUE, C_DARK_TXT,
         app->voice_thread_ctx ? "语音回复" : "语音回答");
    if (it) {
        text(s_body, BODY_FONT, C_DIM, it->title, PAD, 32, W - 2 * PAD, DOTS);
    }
    switch (app->voice) {
    case PAGER_VOICE_RECORDING: {
        // 红色圆 + 随音量变化的外环
        int ring = 92 + app->voice_level * 36 / 100;
        lv_obj_t *halo = box(s_body, (W - ring) / 2, 118 - ring / 2, ring, ring, 0x3A1D21, ring / 2);
        (void)halo;
        lv_obj_t *dot = box(s_body, (W - 84) / 2, 118 - 42, 84, 84, C_RED, 42);
        lv_obj_t *rec = text(dot, TITLE_FONT, C_TEXT, "录音", 0, 0, 0, WRAP);
        lv_obj_center(rec);
        uint32_t sec = (app->now_ms - app->voice_at_ms) / 1000;
        char t[24];
        snprintf(t, sizeof(t), "%lu:%02lu / 0:30", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
        lv_obj_t *tl = text(s_body, TITLE_FONT, C_TEXT, t, 0, 186, 0, WRAP);
        lv_obj_align(tl, LV_ALIGN_TOP_MID, 0, 186);
        hints("正在录音…", "松开 OK 结束");
        break;
    }
    case PAGER_VOICE_STOPPING:
    case PAGER_VOICE_WAIT_ASR:
    case PAGER_VOICE_COMMITTING: {
        lv_obj_t *sp = lv_spinner_create(s_body);
        lv_obj_set_size(sp, 64, 64);
        lv_obj_align(sp, LV_ALIGN_TOP_MID, 0, 80);
        lv_obj_set_style_arc_color(sp, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(sp, lv_color_hex(C_LINE), LV_PART_MAIN);
        const char *msg = app->voice == PAGER_VOICE_COMMITTING ? "正在发送到 Alma…" : "正在识别…";
        lv_obj_t *l = text(s_body, TITLE_FONT, C_TEXT, msg, 0, 0, 0, WRAP);
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 160);
        hints(app->voice == PAGER_VOICE_WAIT_ASR ? "▼ 放弃" : "请稍候", NULL);
        break;
    }
    case PAGER_VOICE_REVIEW:
        text(s_body, BODY_FONT, C_DIM, "识别结果", PAD, 58, 0, WRAP);
        scroll_card(s_body, 82, BODY_H - 84, app->voice_text, C_TEXT);
        hints(app->voice_thread_ctx ? "OK 发送   ▼ 取消" : "OK 使用   ▼ 取消", "长按OK 重录");
        break;
    case PAGER_VOICE_ERROR:
    default:
        text(s_body, TITLE_FONT, C_RED, "没有成功", PAD, 64, 0, WRAP);
        text(s_body, BODY_FONT, C_TEXT, app->voice_text, PAD, 100, W - 2 * PAD, WRAP);
        hints("OK 返回", "长按OK 重录");
        break;
    }
}

static void render_menu(pager_app_t *app)
{
    text(s_body, TITLE_FONT, C_TEXT, "设置", PAD, 2, 0, WRAP);
    static const char *const ROWS[PAGER_MENU_COUNT] = { "音量", "忘记配对", "设备信息", "返回" };
    for (int i = 0; i < PAGER_MENU_COUNT; ++i) {
        bool sel = i == app->cursor;
        lv_obj_t *row = box(s_body, PAD, 40 + i * 40, W - 2 * PAD, 34, sel ? C_CARD_HI : C_CARD, 10);
        if (sel) {
            lv_obj_set_style_border_color(row, lv_color_hex(C_BLUE), 0);
            lv_obj_set_style_border_width(row, 2, 0);
        }
        uint32_t color = (i == PAGER_MENU_FORGET) ? C_RED : C_TEXT;
        text(row, BODY_FONT, color, ROWS[i], 12, 7, 0, WRAP);
        if (i == PAGER_MENU_VOLUME) {
            lv_obj_t *v = text(row, BODY_FONT, C_BLUE, pager_volume_name(app->volume), 0, 0, 0, WRAP);
            lv_obj_align(v, LV_ALIGN_RIGHT_MID, -12, 0);
        }
    }
    hints("▲▼ 选择   OK 执行", "长按▼ 返回");
}

// ===========================================================================
// 浮层
// ===========================================================================
static lv_obj_t *overlay_card(const char *title, const char *body, uint32_t accent)
{
    s_overlay = box(s_scr, 0, 0, W, H, 0x000000, 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_70, 0);
    lv_obj_t *card = box(s_overlay, PAD, 74, W - 2 * PAD, 150, C_CARD, 16);
    lv_obj_set_style_border_color(card, lv_color_hex(accent), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_pad_all(card, 14, 0);
    text(card, TITLE_FONT, accent, title, 0, 0, W - 2 * PAD - 28, DOTS);
    text(card, BODY_FONT, C_TEXT, body, 0, 36, W - 2 * PAD - 28, WRAP);
    return card;
}

static void render_overlay(pager_app_t *app)
{
    if (s_overlay) {
        lv_obj_delete(s_overlay);
        s_overlay = NULL;
    }
    pager_item_t *it = pager_app_view_item(app);
    char body[200];
    switch (app->overlay) {
    case PAGER_OV_CONFIRM_ALLOW:
        snprintf(body, sizeof(body), "工具：%s\n只允许这一次调用。", it && it->tool[0] ? it->tool : "未知");
        overlay_card("允许一次？", body, C_AMBER);
        hints("再按 OK 确认允许", "▼ 取消");
        break;
    case PAGER_OV_CONFIRM_SUBMIT:
        snprintf(body, sizeof(body), "共 %u 个问题已作答，提交后不可修改。",
                 it ? (unsigned)it->n_questions : 0u);
        overlay_card("提交答案？", body, C_BLUE);
        hints("OK 提交", "▼ 返回修改");
        break;
    case PAGER_OV_CONFIRM_FORGET:
        overlay_card("忘记配对？",
                     "将删除本机保存的所有蓝牙配对。请同时在 Mac 的蓝牙设置中移除本设备，再重新配对。",
                     C_RED);
        hints("OK 确认", "▼ 取消");
        break;
    case PAGER_OV_INFO: {
        snprintf(body, sizeof(body), "%s\n地址 %s\n配对 %s\n固件 %s\n可用内存 %lu KB", app->ble_name,
                 app->ble_addr[0] ? app->ble_addr : "-", pager_app_paired(app) ? "已配对" : "未配对",
                 app->fw, (unsigned long)(esp_get_free_heap_size() / 1024));
        lv_obj_t *card = overlay_card("设备信息", body, C_BLUE);
        lv_obj_set_height(card, 176);
        hints("按任意键关闭", NULL);
        break;
    }
    default:
        break;
    }
    if (s_overlay) {
        // 提示栏在浮层之上保持清晰可读（浮层的暗色遮罩只压住内容区）。
        lv_obj_move_foreground(s_hint1);
        lv_obj_move_foreground(s_hint2);
    }
}

// ===========================================================================
// 入口
// ===========================================================================
void pager_ui_init(void)
{
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_scr);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    // 状态条
    s_status_dot = box(s_scr, 26, STATUS_Y + 5, 9, 9, C_FAINT, 5);
    s_status_text = text(s_scr, BODY_FONT, C_DIM, "", 40, STATUS_Y, 120, DOTS);
    s_battery = text(s_scr, BODY_FONT, C_DIM, "", 0, STATUS_Y, 0, WRAP);

    // 内容区
    s_body = box(s_scr, 0, BODY_Y, W, BODY_H, C_BG, 0);

    // 提示栏：细分隔线 + 两行居中文字
    box(s_scr, 24, HINT_Y - 2, W - 48, 1, C_LINE, 0);
    s_hint1 = text(s_scr, BODY_FONT, C_DIM, "", 0, HINT_Y + 2, W - 2 * PAD, DOTS);
    lv_obj_set_style_text_align(s_hint1, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_x(s_hint1, PAD);
    s_hint2 = text(s_scr, BODY_FONT, C_FAINT, "", 0, HINT_Y + 21, W - 2 * PAD, DOTS);
    lv_obj_set_style_text_align(s_hint2, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_x(s_hint2, PAD);

    // 提示条（toast）
    s_toast = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_toast);
    lv_obj_set_size(s_toast, W - 2 * PAD, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_toast, 12, 0);
    lv_obj_set_style_pad_all(s_toast, 8, 0);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -(HINT_H + 12));
    lv_obj_t *tl = text(s_toast, BODY_FONT, C_TEXT, "", 0, 0, W - 2 * PAD - 16, WRAP);
    lv_obj_set_style_text_align(tl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);

    // 启动画面
    lv_obj_t *t = text(s_body, TITLE_FONT, C_TEXT, "Alma 传呼机", 0, 0, 0, WRAP);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -16);
    lv_obj_t *s = text(s_body, BODY_FONT, C_DIM, "正在启动…", 0, 0, 0, WRAP);
    lv_obj_align(s, LV_ALIGN_CENTER, 0, 18);

    lv_screen_load(s_scr);
}

void pager_ui_render(pager_app_t *app)
{
    if (s_scr == NULL) return;
    render_status(app);
    lv_obj_clean(s_body);
    hints(NULL, NULL);
    switch (app->screen) {
    case PAGER_SCR_HOME:
        render_home(app);
        break;
    case PAGER_SCR_PAIR:
        render_pair(app);
        break;
    case PAGER_SCR_ITEM: {
        pager_item_t *it = pager_app_view_item(app);
        if (it == NULL) {
            render_home(app);
        } else if (it->kind == PAGER_ITEM_APPROVAL) {
            render_approval(app, it);
        } else if (it->kind == PAGER_ITEM_QUESTION) {
            render_question(app, it);
        } else {
            render_done(app, it);
        }
        break;
    }
    case PAGER_SCR_VOICE:
        render_voice(app);
        break;
    case PAGER_SCR_MENU:
        render_menu(app);
        break;
    }
    render_overlay(app);   // 浮层会覆盖提示栏文案
    render_toast(app);
}
