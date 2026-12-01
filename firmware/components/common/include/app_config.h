#pragma once
#include <stdint.h>

#include "esp_timer.h"

// Cấu hình chung node/gateway (docs/DESIGN.md §4.1)

// ===== ESP-NOW =====
// Kênh khi gateway chưa nối Wi-Fi. Đã nối hotspot thì ESP-NOW chạy theo kênh của hotspot,
// nút tự dò kênh (SCAN_*) và nhớ kênh tìm được trong NVS.
#define ESPNOW_CHANNEL        1
#define CHANNEL_MAX           13
#define NUM_ZONES             3

// MAC Wi-Fi STA thật của từng board (đọc bằng lệnh `mac` trên console, hoặc `esptool.py -p COMx read_mac`).
// Đổi board thì sửa ở đây rồi build + nạp lại CẢ 4 board.
static const uint8_t GATEWAY_MAC[6]         = {0x70, 0x4B, 0xCA, 0x6E, 0xBC, 0x68};
static const uint8_t NODE_MAC[NUM_ZONES][6] = {
    {0x8C, 0x94, 0xDF, 0x4B, 0xEE, 0x00},  // Zone 1
    {0x8C, 0x94, 0xDF, 0x4C, 0x01, 0x84},  // Zone 2
    {0x8C, 0x94, 0xDF, 0x46, 0xC3, 0x9C},  // Zone 3
};

// ===== Chân (node) =====
#define PIN_SOIL_ADC_CHANNEL  ADC_CHANNEL_6  // GPIO34, ADC1
#define PIN_DHT               27             // DHT22 DATA (kéo lên 4.7–10k)
#define PIN_RELAY             26             // relay active-HIGH (module kích mức cao)
#define PIN_LED               2
#define RELAY_ON_LEVEL        1              // đổi 0/1 cả hai dòng nếu relay chạy ngược
#define RELAY_OFF_LEVEL       0

// ===== Màn hình TFT SPI (gateway) =====
// Màn 2.4"/2.8": ILI9341 320x240. Màn 4.0": ST7796S 480x320.
#define LCD_ENABLED           1              // 0 = gateway không có màn hình
#define LCD_CTRL_ILI9341      1
#define LCD_CTRL_ST7789       2
#define LCD_CTRL_ST7796       3
#define LCD_CONTROLLER        LCD_CTRL_ST7796   // LCD_CTRL_ILI9341 / LCD_CTRL_ST7789 / LCD_CTRL_ST7796
#define LCD_WIDTH             480            // chiều ngang khi xoay ngang: 320 (2.4"/2.8") hoặc 480 (4.0")
#define LCD_HEIGHT            320            // 240 (2.4"/2.8") hoặc 320 (4.0")
#define LCD_PIN_SCLK          18             // SCK / CLK
#define LCD_PIN_MOSI          23             // SDI / MOSI / SDA
#define LCD_PIN_CS            22
#define LCD_PIN_DC            21             // DC / RS / A0
#define LCD_PIN_RST           4              // RESET
#define LCD_PIN_BL            16             // LED / BL (đèn nền), -1 nếu nối thẳng 3V3
#define LCD_SPI_HZ            (20 * 1000 * 1000)
#define LCD_SWAP_RB           0              // đỏ và xanh dương bị đảo màu thì đặt 1
#define LCD_MIRROR            0              // chữ bị lật như soi gương thì đổi 0 <-> 1
#define LCD_INVERT            0              // màu bị âm bản (nền trắng) thì đổi 0 <-> 1
#define LCD_FLIP              0              // hình bị lộn ngược 180° thì đặt 1
#define LCD_REFRESH_MS        1000

// ===== Cảm ứng XPT2046 trên module TFT (gateway) =====
// TOUCH_BITBANG 1: cảm ứng trên chân riêng, không chung dây nào với màn:
//   T_CLK -> GPIO14, T_DIN -> GPIO13, T_DO -> GPIO19, T_CS -> GPIO5
// TOUCH_BITBANG 0: chung bus SPI với màn: T_CLK -> GPIO18, T_DIN -> GPIO23 (cùng chân SCK/SDI của màn),
//   T_DO -> GPIO19, T_CS -> GPIO5
#define TOUCH_ENABLED         1              // 0 = không nối cảm ứng (màn chỉ hiển thị)
#define TOUCH_BITBANG         1
#define TOUCH_PIN_CLK         14             // T_CLK (chỉ dùng khi TOUCH_BITBANG 1)
#define TOUCH_PIN_MOSI        13             // T_DIN (chỉ dùng khi TOUCH_BITBANG 1)
#define TOUCH_PIN_CS          5              // T_CS
#define TOUCH_PIN_MISO        19             // T_DO
#define TOUCH_PIN_IRQ         -1             // T_IRQ: không nối, phát hiện chạm bằng đo lực nhấn (Z)
#define TOUCH_SPI_HZ          (2 * 1000 * 1000)
#define TOUCH_POLL_MS         20
// Hiệu chuẩn: chạm 4 góc, đọc dòng log "touch raw=(x,y)" trên console rồi điền min/max.
#define TOUCH_RAW_X_MIN       300
#define TOUCH_RAW_X_MAX       3800
#define TOUCH_RAW_Y_MIN       300
#define TOUCH_RAW_Y_MAX       3800
#define TOUCH_SWAP_XY         1              // màn xoay ngang: trục X màn = trục Y cảm ứng
#define TOUCH_INV_X           1              // chạm trái mà điểm nhận ở bên phải thì đổi 0 <-> 1
#define TOUCH_INV_Y           1              // chạm trên mà điểm nhận ở dưới thì đổi 0 <-> 1
#define TOUCH_Z_MIN           300            // lực nhấn tối thiểu (lọc chạm hờ)
#define TOUCH_DEBUG           1              // 1 = in giá trị thô cảm ứng mỗi 0.5 s (chẩn đoán đấu dây)
#define CTRL_IDLE_MS          60000          // màn điều khiển zone: không chạm bấy nhiêu thì về màn chính

// ===== Thời gian =====
#define TELEMETRY_PERIOD_MS   30000
#define TELEMETRY_FIRST_MS    2000    // gói đầu sau boot (+ zone giây để lệch pha)
#define SENSOR_PERIOD_MS      1000
#define AIR_PERIOD_MS         5000    // DHT22: tối thiểu 2 s giữa 2 lần đọc
#define AIR_FIRST_MS          2000    // DHT22 cần ~2 s sau khi cấp nguồn
#define NODE_OFFLINE_MS       90000   // gateway: 3 chu kỳ không nhận
#define BEACON_PERIOD_MS      60000
#define STAT_PERIOD_MS        60000   // gateway: chu kỳ in dòng "stat" (mất gói theo zone)
#define STAT_MAX_GAP          100     // khoảng nhảy seq lớn hơn = nút đã reset, không tính mất gói
#define FALLBACK_TIMEOUT_MS   300000  // node: 5 phút không nghe gateway
#define SERVER_TIMEOUT_MS     180000  // gateway: không nghe server 3 phút thì ngừng beacon
#define WIFI_RETRY_MS         5000    // gateway: thử nối lại hotspot
#define MQTT_KEEPALIVE_S      15
#define MQTT_RETRY_MS         5000
#define MQTT_RESOLVE_FAILS    3       // nối broker lỗi liên tiếp bấy nhiêu lần thì phân giải lại tên laptop
#define MDNS_TIMEOUT_MS       3000
#define MQTT_DEFAULT_PORT     1883
#define CMD_RETRY_MAX         3
#define CMD_ACK_TIMEOUT_MS    300
#define CMD_MAX_AGE_S         10      // gateway: lệnh tưới/dừng cũ hơn bấy nhiêu giây (theo giờ server) thì bỏ
#define TX_RETRY_MAX          2       // node: gửi lại khi lỗi lớp MAC
#define TX_WAIT_MS            100     // node: chờ callback gửi
#define SCAN_AFTER_FAILS      2       // node: số lần gửi lỗi liên tiếp (đã gồm gửi lại) thì dò kênh
#define SCAN_ROUNDS           2       // node: số vòng thử kênh 1..CHANNEL_MAX mỗi lần dò
#define SCAN_RETRY_MS         60000   // node: dò không thấy gateway thì đợi bấy nhiêu mới dò lại

// ===== Cảm biến (node) =====
#define SOIL_OVERSAMPLE       16      // số lần đọc ADC lấy trung bình mỗi mẫu
#define SOIL_MEDIAN_N         5       // cửa sổ median
#define SOIL_EMA_ALPHA        0.2f    // hệ số EMA
#define ADC_DEFAULT_DRY       3000    // giá trị mặc định khi chưa hiệu chuẩn
#define ADC_DEFAULT_WET       1300
#define ADC_VALID_MIN         100     // ngoài khoảng này coi như lỗi cảm biến
#define ADC_VALID_MAX         4000
#define ADC_CAL_MARGIN        300     // cho phép vượt mốc khô/ướt đã hiệu chuẩn
#define CAL_MIN_SPAN          500     // khô - ướt tối thiểu
#define PUMP_TASK_PERIOD_MS   100

// ===== An toàn bơm =====
#define PUMP_MAX_S            30
#define PUMP_COOLDOWN_MS      600000  // 10 phút
#define FALLBACK_WATER_S      10
#define DEFAULT_SOIL_LOW_X10  350     // 35.0 %

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}
