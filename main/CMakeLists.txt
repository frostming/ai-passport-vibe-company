idf_component_register(
    SRCS "main.c"
         "pager_adpcm.c"
         "pager_app.c"
         "pager_audio.c"
         "pager_ble.c"
         "pager_fonts.c"
         "pager_json.c"
         "pager_proto.c"
         "pager_queue.c"
         "pager_ring.c"
         "pager_settings.c"
         "pager_ui.c"
         "pager_utf8.c"
    INCLUDE_DIRS "."
    REQUIRES bsp bt esp_timer nvs_flash
)

# Alma Pager 中文字体（tools/pager_fonts.py 生成，来源与授权见 assets/README）。
# 体积：pager_font_16 约 0.95 MB Flash（完整 GB2312），其余两个合计约 0.1 MB。
target_sources(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/pager_font_16.c"
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/pager_font_24.c"
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/pager_font_num_44.c"
)
