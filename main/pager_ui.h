// main/pager_ui.h —— Alma 传呼机 LVGL 界面（240×320 竖屏，全新视觉，不复用 demo 外壳）。
//
// 视觉语言：深色背景 #0E1116；顶部状态条（连接状态圆点 + 文案、右上角电量）；
// 内容区用圆角卡片；每类条目有自己的强调色（审批 琥珀、提问 蓝紫、完成 绿、错误 红）；
// 底部固定两行按键提示（第一行短按、第二行长按）。屏幕四角由 BSP 统一做 30 px 圆角遮罩，
// 布局已为四角留出内边距。
// 线程：所有函数都必须在持有 bsp_lvgl_lock() 时调用（应用任务中）。
#pragma once

#include "pager_app.h"

#ifdef __cplusplus
extern "C" {
#endif

// 创建界面骨架并显示启动画面。需先调用 pager_fonts_init()。
void pager_ui_init(void);

// 按应用状态重绘。app 不是 const：详情滚动步数会按实际内容高度被钳位/回绕
// （只有界面知道内容高度）。调用者是唯一修改 app 的应用任务，因此没有数据竞争。
void pager_ui_render(pager_app_t *app);

#ifdef __cplusplus
}
#endif
