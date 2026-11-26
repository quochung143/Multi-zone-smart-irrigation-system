// Gateway: đọc cảm ứng XPT2046, chung bus VSPI với màn hoặc tự tạo xung trên chân riêng (TOUCH_BITBANG)
#include "touch.h"

#include <stdlib.h>

#include "app_config.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "lcd.h"

// Byte điều khiển: S=1, kênh A2..A0, 12 bit, vi sai, PD=00 (giữ PENIRQ bật giữa các lần đo)
#define CMD_X   0xD0
#define CMD_Y   0x90
#define CMD_Z1  0xB0
#define CMD_Z2  0xC0
#define SAMPLES 5

static const char *TAG = "touch";
static bool ready;
static int last_a, last_b;

#if TOUCH_BITBANG
// ===== Chân riêng, tự tạo xung (không qua driver SPI, không chung dây với màn) =====
#include "esp_rom_sys.h"

esp_err_t touch_init(void)
{
    gpio_config_t out = {.mode = GPIO_MODE_OUTPUT,
                         .pin_bit_mask = (1ULL << TOUCH_PIN_CLK) | (1ULL << TOUCH_PIN_MOSI) | (1ULL << TOUCH_PIN_CS)};
    gpio_config(&out);
    gpio_set_level(TOUCH_PIN_CS, 1);
    gpio_set_level(TOUCH_PIN_CLK, 0);
    // T_DO kéo lên: dây hở / chip không trả lời thì đọc ra 4095 (phân biệt với chip trả 0)
    gpio_config_t in = {.mode = GPIO_MODE_INPUT, .pin_bit_mask = 1ULL << TOUCH_PIN_MISO,
                        .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&in);
#if TOUCH_PIN_IRQ >= 0
    in.pin_bit_mask = 1ULL << TOUCH_PIN_IRQ;
    gpio_config(&in);
#endif
    ready = true;
    ESP_LOGI(TAG, "bit-bang CLK=%d DIN=%d DO=%d CS=%d", TOUCH_PIN_CLK, TOUCH_PIN_MOSI, TOUCH_PIN_MISO, TOUCH_PIN_CS);
    return ESP_OK;
}

// 24 xung như SPI mode 0: 8 bit lệnh, rồi 16 bit đọc về (12 bit kết quả + 3 bit 0 cuối)
static int rd(uint8_t c)
{
    uint32_t v = 0;
    gpio_set_level(TOUCH_PIN_CS, 0);
    esp_rom_delay_us(1);
    for (int i = 0; i < 24; i++) {
        gpio_set_level(TOUCH_PIN_MOSI, i < 8 ? (c >> (7 - i)) & 1 : 0);
        esp_rom_delay_us(1);
        gpio_set_level(TOUCH_PIN_CLK, 1);
        esp_rom_delay_us(1);
        v = (v << 1) | (uint32_t)gpio_get_level(TOUCH_PIN_MISO);
        gpio_set_level(TOUCH_PIN_CLK, 0);
    }
    gpio_set_level(TOUCH_PIN_CS, 1);
    return (int)((v >> 3) & 0x0FFF);
}

#else
// ===== Chung bus SPI với màn =====
static spi_device_handle_t dev;

esp_err_t touch_init(void)
{
    spi_device_interface_config_t cfg = {
        .clock_speed_hz = TOUCH_SPI_HZ,
        .mode = 0,
        .spics_io_num = TOUCH_PIN_CS,
        .queue_size = 1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(LCD_SPI_HOST, &cfg, &dev), TAG, "add device");
    // T_DO ở trạng thái hở khi T_CS cao; kéo lên để dây hở đọc ra 4095 (phân biệt với chip trả 0)
    gpio_set_pull_mode(TOUCH_PIN_MISO, GPIO_PULLUP_ONLY);
#if TOUCH_PIN_IRQ >= 0
    gpio_config_t in = {.mode = GPIO_MODE_INPUT, .pin_bit_mask = 1ULL << TOUCH_PIN_IRQ,
                        .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&in);
#endif
    ready = true;
    return ESP_OK;
}

static int rd(uint8_t c)
{
    spi_transaction_t t = {
        .length = 24,
        .flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
        .tx_data = {c, 0, 0},
    };
    if (spi_device_polling_transmit(dev, &t) != ESP_OK) return 0;
    return (((t.rx_data[1] << 8) | t.rx_data[2]) >> 3) & 0x0FFF;  // 12 bit
}
#endif

static int cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

// Trung bình 3 mẫu giữa của SAMPLES lần đo (bỏ mẫu nhiễu ở hai đầu)
static int read_axis(uint8_t c)
{
    int v[SAMPLES];
    for (int i = 0; i < SAMPLES; i++) v[i] = rd(c);
    qsort(v, SAMPLES, sizeof(int), cmp_int);
    return (v[1] + v[2] + v[3]) / 3;
}

static int map(int raw, int lo, int hi, int size, bool inv)
{
    int p = (raw - lo) * size / (hi - lo);
    if (p < 0) p = 0;
    if (p >= size) p = size - 1;
    return inv ? size - 1 - p : p;
}

bool touch_read(int *x, int *y)
{
    if (!ready) return false;
#if TOUCH_PIN_IRQ >= 0
    if (gpio_get_level(TOUCH_PIN_IRQ)) return false;  // PENIRQ mức cao = không chạm
#endif
    // Không có T_IRQ: đo lực nhấn Z bên dưới để biết có chạm hay không

    int z1 = rd(CMD_Z1), z2 = rd(CMD_Z2);
    // Dây T_DO hở/chập: đọc toàn 0 hoặc toàn 4095, đừng coi là đang chạm
    if ((z1 == 0 && z2 == 0) || (z1 == 4095 && z2 == 4095)) return false;
    int z = z1 + 4095 - z2;
    if (z < TOUCH_Z_MIN) return false;
    int rx = read_axis(CMD_X);
    int ry = read_axis(CMD_Y);
    // Đo lại lực nhấn: nhả tay giữa chừng thì toạ độ vừa đọc không tin được
    z = rd(CMD_Z1) + 4095 - rd(CMD_Z2);
    if (z < TOUCH_Z_MIN) return false;

    int a = TOUCH_SWAP_XY ? ry : rx;
    int b = TOUCH_SWAP_XY ? rx : ry;
    *x = map(a, TOUCH_RAW_X_MIN, TOUCH_RAW_X_MAX, LCD_W, TOUCH_INV_X);
    *y = map(b, TOUCH_RAW_Y_MIN, TOUCH_RAW_Y_MAX, LCD_H, TOUCH_INV_Y);
    last_a = a;
    last_b = b;
    return true;
}

void touch_debug_dump(void)
{
    if (!ready) return;
    int z1 = rd(CMD_Z1), z2 = rd(CMD_Z2), x = rd(CMD_X), y = rd(CMD_Y);
    ESP_LOGI(TAG, "dbg z1=%d z2=%d z=%d x=%d y=%d", z1, z2, z1 + 4095 - z2, x, y);
}

void touch_last_raw(int *a, int *b)
{
    *a = last_a;
    *b = last_b;
}
