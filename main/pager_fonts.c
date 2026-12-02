// main/pager_fonts.c —— 字体描述符与 fallback 链。详见 pager_fonts.h。
#include "pager_fonts.h"

#include <stdbool.h>

// 由 tools/pager_fonts.py 生成，源码位于 assets/fonts/，在 main/CMakeLists.txt 中编译。
LV_FONT_DECLARE(pager_font_16);
LV_FONT_DECLARE(pager_font_24);
LV_FONT_DECLARE(pager_font_num_44);

// 生成的字体描述符是 const（位于 Flash）。fallback 字段需要可写，因此按 LVGL 文档的做法
// 浅拷贝到 RAM 中的描述符（每个约 60 字节；位图与字形表仍引用 Flash 中的原数据）。
static lv_font_t s_body;
static lv_font_t s_title;
static lv_font_t s_number;
static bool s_ready;

void pager_fonts_init(void)
{
    if (s_ready) return;
    s_body = pager_font_16;
    s_body.fallback = &lv_font_montserrat_16;   // LV_SYMBOL_* 图标（电池等）
    s_title = pager_font_24;
    s_title.fallback = &s_body;                  // 静态子集之外的字符退回正文字体
    s_number = pager_font_num_44;
    s_number.fallback = &s_title;
    s_ready = true;
}

const lv_font_t *pager_font_body(void)
{
    return &s_body;
}

const lv_font_t *pager_font_title(void)
{
    return &s_title;
}

const lv_font_t *pager_font_number(void)
{
    return &s_number;
}

bool pager_font_has_glyph(const lv_font_t *font, uint32_t codepoint)
{
    if (font == NULL) return false;
    lv_font_glyph_dsc_t glyph = { 0 };
    return lv_font_get_glyph_dsc(font, &glyph, codepoint, 0) && !glyph.is_placeholder;
}
