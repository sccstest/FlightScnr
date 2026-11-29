#pragma once
#include "esp_lcd_types.h"
#ifdef __cplusplus
extern "C" {
#endif
esp_err_t esp_lcd_panel_init(esp_lcd_panel_handle_t panel);
esp_err_t esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t panel, int x_start, int y_start,
                                    int x_end, int y_end, const void* color_data);
#ifdef __cplusplus
}
#endif
