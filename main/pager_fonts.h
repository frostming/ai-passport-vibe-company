// main/pager_fonts.h —— Alma 传呼机使用的 LVGL 字体与 fallback 链。
//
// 字体（生成流程见 tools/pager_fonts.py 与 assets/README）：
//   pager_font_16  正文 16 px：ASCII + 完整 GB2312（7445 字）+ 常用全角/中文标点与符号
//                  + 所有静态界面文案。用于一切动态文本（会话标题、问题、回复、识别结果）。
//                  fallback → lv_font_montserrat_16（仅提供 LV_SYMBOL_* 图标）。
//   pager_font_24  标题 24 px：ASCII + 静态界面文案的字符子集。只用于固定文案；
//                  fallback → pager_font_16，即使误用于动态文本也只会退回 16 px 而不是方框。
//   pager_font_num 数字 44 px：0-9 与少量分隔符，用于配对码与录音计时。
//                  fallback → pager_font_24。
// 字符不在整条链中时，LVGL（CONFIG_LV_USE_FONT_PLACEHOLDER=y）绘制可见的占位方框。
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

// 初始化可写描述符与 fallback 链。必须在 bsp_lvgl_init() 成功后、创建任何使用这些
// 字体的控件之前调用一次；重复调用安全。不需要持有 LVGL 锁（只写本模块的静态变量）。
void pager_fonts_init(void);

// 返回初始化后的字体（生命周期为整个程序）。
const lv_font_t *pager_font_body(void);    // 16 px
const lv_font_t *pager_font_title(void);   // 24 px
const lv_font_t *pager_font_number(void);  // 44 px

// 码点是否被正文字体链覆盖（不含占位）。用于启动自检日志；需在 LVGL 上下文或持锁调用。
bool pager_font_has_glyph(const lv_font_t *font, uint32_t codepoint);

#ifdef __cplusplus
}
#endif
