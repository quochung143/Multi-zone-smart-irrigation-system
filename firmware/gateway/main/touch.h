#pragma once
#include <stdbool.h>

#include "esp_err.h"

// Cảm ứng điện trở XPT2046 trên module TFT, dùng chung bus SPI với màn (gọi sau lcd_init).
// Chỉ gọi từ task màn hình: cùng task với lcd_* nên không tranh bus.
esp_err_t touch_init(void);
// true nếu đang chạm; (x, y) theo toạ độ màn 320x240 (đã hiệu chuẩn bằng TOUCH_* trong app_config.h)
bool touch_read(int *x, int *y);
// Giá trị thô (đã đổi trục theo TOUCH_SWAP_XY) của lần chạm gần nhất, để hiệu chuẩn TOUCH_RAW_*
void touch_last_raw(int *a, int *b);
// In giá trị thô z1/z2/x/y ra console (bật bằng TOUCH_DEBUG trong app_config.h)
void touch_debug_dump(void);
