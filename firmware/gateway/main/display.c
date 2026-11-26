// Gateway: màn hình TFT 320x240 hiển thị trạng thái 3 zone, server và lệnh gần nhất.
// Có cảm ứng (TOUCH_ENABLED): chạm vào khối zone để mở màn điều khiển zone đó.
//
// Màn chính:
//  ┌──────────────────────────────────────┐
//  │ IRRIGATION GW                 MQTT OK │  thanh tiêu đề: trạng thái broker
//  │                             SERVER OK │                 và server
//  │ 12:43:08 MyHotspot 192.168.43.12 c6   │  giờ, hotspot, IP gateway, kênh Wi-Fi/ESP-NOW
//  ├──────────────────────────────────────┤
//  │ Z1 ONLINE           -49dBm   12s      │  3 khối zone, mỗi khối 3 dòng
//  │ Dat 43.2%  T 28.4C  H 71.2%           │
//  │ Bom OFF  NORMAL   NGHI                │
//  ├──────────────────────────────────────┤
//  │ Lenh: Z1 #47792 -> ok (5s)            │  kết quả lệnh gần nhất
//  └──────────────────────────────────────┘
//
// Màn điều khiển zone (chạm thanh tiêu đề để quay lại; 60 s không chạm thì tự về màn chính):
//  ┌──────────────────────────────────────┐
//  │ < ZONE 1                       ONLINE │
//  │ Dat 43.2%  T 28.4C  H 71.2%           │
//  │ Bom ON  con 7s   NORMAL   -49dBm 12s  │
//  │  [  5s  ]   [  10s  ]   [  20s  ]     │  tưới (force: bỏ qua cooldown, vẫn giới hạn max)
//  │  [          DUNG TUOI           ]     │  dừng bơm
//  │ Z1 tuoi 10s: OK                       │  kết quả lệnh vừa bấm
//  └──────────────────────────────────────┘
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "app_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gw.h"
#include "lcd.h"
#include "touch.h"

#define TZ_OFFSET_S  (7 * 3600)  // giờ Việt Nam (UTC+7)
// Bố cục tính theo kích thước màn: 320x240 (40 cột) hoặc 480x320 (60 cột)
#define FONT_ROW     16
#define CHAR_W       8
#define COLS         (LCD_W / CHAR_W)
#define HEADER_H     32
#define ZONE_Y0      58
#define FOOTER_Y     (LCD_H - FONT_ROW)
#define ZONE_H       ((FOOTER_Y - 3 - (ZONE_Y0 - 4)) / NUM_ZONES)  // 55 / 82
#define ZONE_ROW     ((ZONE_H - 6) / 3)                            // khoảng cách 3 dòng trong khối zone
#define MAX_SEGS     32
#define SEG_LINK     (4 + NUM_ZONES * 8)  // sau ô footer
#define RESET_SHOW_S 1800                   // hiện "RESET ..." trên khối zone bấy nhiêu giây

// Màn điều khiển zone
#define CTRL_HEADER_H   40
#define CTRL_BTN_Y      90
#define CTRL_BTN_H      (LCD_H / 4)
#define CTRL_STOP_Y     (CTRL_BTN_Y + CTRL_BTN_H + 10)
#define CTRL_STOP_H     (LCD_H * 5 / 24)
#define CTRL_BTN_W      ((LCD_W - 32) / 3)  // 3 nút, lề 8, khoảng cách 8
#define CTRL_STATUS_Y   (LCD_H - FONT_ROW)
#define CTRL_REFRESH_MS 200   // nhanh hơn màn chính để thấy kết quả lệnh ngay
#define NUM_BTNS        4
#define SEG_STATUS      5     // ô dòng trạng thái của màn điều khiển

typedef struct {
    int         x, y, w, h;
    const char *label;
    uint16_t    dur_s;  // 0 = dừng
} button_t;

static const button_t BTNS[NUM_BTNS] = {
    {8, CTRL_BTN_Y, CTRL_BTN_W, CTRL_BTN_H, "5s", 5},
    {16 + CTRL_BTN_W, CTRL_BTN_Y, CTRL_BTN_W, CTRL_BTN_H, "10s", 10},
    {24 + 2 * CTRL_BTN_W, CTRL_BTN_Y, CTRL_BTN_W, CTRL_BTN_H, "20s", 20},
    {8, CTRL_STOP_Y, LCD_W - 16, CTRL_STOP_H, "DUNG TUOI", 0},
};

// Trạng thái giao diện (chỉ task màn hình đụng tới)
static int         screen;            // 0 = màn chính, 1..NUM_ZONES = điều khiển zone đó
static uint32_t    last_touch_ms;
static int         pressed_btn = -1;
static int         btn_enabled = -1;  // trạng thái nút đã vẽ (-1 = chưa vẽ)
static uint16_t    pend_seq;          // lệnh vừa bấm, đang chờ ACK (0 = không có)
static uint16_t    pend_dur;
static int         water_zone;        // lần tưới gần nhất bật từ màn này: zone và lúc dự kiến tắt
static uint32_t    water_end_ms;
static const char *note;              // dòng trạng thái khi không có lệnh đang chờ

static const char *TAG = "display";

// Ô chữ đã vẽ: chỉ vẽ lại khi nội dung hoặc màu đổi
typedef struct {
    char     text[COLS + 4];
    uint16_t fg;
    bool     drawn;
} seg_cache_t;
static seg_cache_t cache[MAX_SEGS];

static void seg(int id, int col, int y, const char *text, uint16_t fg, uint16_t bg, int scale, int width)
{
    seg_cache_t *c = &cache[id];
    if (c->drawn && c->fg == fg && strcmp(c->text, text) == 0) return;
    lcd_text(col * CHAR_W, y, text, fg, bg, scale, width);
    strlcpy(c->text, text, sizeof(c->text));
    c->fg = fg;
    c->drawn = true;
}

static void fmt_age(char *out, size_t n, uint32_t s)
{
    if (s < 60) snprintf(out, n, "%lus", (unsigned long)s);
    else if (s < 3600) snprintf(out, n, "%lup", (unsigned long)(s / 60));
    else snprintf(out, n, "%luh", (unsigned long)(s / 3600));
}

static void draw_static(void)
{
    lcd_fill(0, 0, LCD_W, HEADER_H, COLOR_BLUE);
    lcd_text(8, 0, "IRRIGATION GW", COLOR_WHITE, COLOR_BLUE, 2, 0);
    for (int i = 0; i <= NUM_ZONES; i++) {
        int y = (i == NUM_ZONES) ? FOOTER_Y - 3 : ZONE_Y0 - 4 + i * ZONE_H;
        lcd_fill(0, y, LCD_W, 1, COLOR_DARK);
    }
}

static void draw_header(void)
{
    net_status_t n;
    net_get_status(&n);
    bool alive = server_alive();
    const char *link = n.mqtt ? "MQTT OK" : n.wifi ? "MQTT --" : "WIFI --";
    seg(SEG_LINK, COLS - 10, 0, link, n.mqtt ? COLOR_GREEN : COLOR_RED, COLOR_BLUE, 1, 10);
    seg(0, COLS - 10, 16, alive ? "SERVER OK" : "SERVER --", alive ? COLOR_GREEN : COLOR_RED, COLOR_BLUE, 1, 10);

    char line[64];
    uint32_t epoch = server_epoch_now();
    if (epoch) {
        time_t t = (time_t)epoch + TZ_OFFSET_S;
        struct tm tm;
        gmtime_r(&t, &tm);
        snprintf(line, sizeof(line), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    } else {
        snprintf(line, sizeof(line), "--:--:--");
    }
    seg(1, 0, 36, line, COLOR_WHITE, COLOR_BLACK, 1, 9);

    uint16_t color = COLOR_GREY;
    if (!n.ssid[0]) {
        snprintf(line, sizeof(line), "WiFi chua cau hinh (console)");
        color = COLOR_ORANGE;
    } else if (n.wifi) {
        snprintf(line, sizeof(line), "%.10s %s c%u", n.ssid, n.ip, n.channel);
    } else {
        snprintf(line, sizeof(line), "Dang noi %.20s...", n.ssid);
        color = COLOR_YELLOW;
    }
    seg(2, 9, 36, line, color, COLOR_BLACK, 1, COLS - 9);
}

static void draw_zone(int zone)
{
    zone_view_t v;
    uplink_zone_view(zone, &v);
    int y = ZONE_Y0 + (zone - 1) * ZONE_H;
    int id = 3 + (zone - 1) * 8;
    char s[64], a[12];

    snprintf(s, sizeof(s), "Z%d", zone);
    seg(id, 0, y, s, COLOR_CYAN, COLOR_BLACK, 1, 3);

    const char *status;
    uint16_t color;
    if (!v.configured) status = "CHUA CAU HINH MAC", color = COLOR_DARK;
    else if (!v.has_tel && !v.online) status = "CHO DU LIEU...", color = COLOR_YELLOW;
    else if (v.online) status = "ONLINE", color = COLOR_GREEN;
    else status = "OFFLINE", color = COLOR_RED;
    seg(id + 1, 3, y, status, color, COLOR_BLACK, 1, 17);

    if (!v.configured || !v.has_tel) {
        seg(id + 2, COLS - 20, y, "", COLOR_WHITE, COLOR_BLACK, 1, 20);
        seg(id + 3, 0, y + ZONE_ROW, "", COLOR_WHITE, COLOR_BLACK, 1, COLS);
        seg(id + 4, 0, y + 2 * ZONE_ROW, "", COLOR_WHITE, COLOR_BLACK, 1, 8);
        seg(id + 5, 8, y + 2 * ZONE_ROW, "", COLOR_WHITE, COLOR_BLACK, 1, 9);
        seg(id + 6, 17, y + 2 * ZONE_ROW, "", COLOR_WHITE, COLOR_BLACK, 1, 5);
        seg(id + 7, 23, y + 2 * ZONE_ROW, "", COLOR_WHITE, COLOR_BLACK, 1, COLS - 23);
        return;
    }

    const msg_telemetry_t *t = &v.tel;
    fmt_age(a, sizeof(a), v.age_s);
    snprintf(s, sizeof(s), "%4ddBm  %s truoc", v.rssi, a);
    seg(id + 2, COLS - 20, y, s, COLOR_GREY, COLOR_BLACK, 1, 20);

    char soil[16], air[24];
    if (t->flags & FLAG_ADC_ERR) snprintf(soil, sizeof(soil), "Dat LOI  ");
    else snprintf(soil, sizeof(soil), "Dat %4.1f%%", t->soil_x10 / 10.0f);
    if (t->flags & FLAG_AIR_ERR) snprintf(air, sizeof(air), "DHT22 LOI");
    else snprintf(air, sizeof(air), "T %4.1fC  H %4.1f%%", t->temp_x100 / 100.0f, t->hum_x100 / 100.0f);
    snprintf(s, sizeof(s), "%s  %s", soil, air);
    seg(id + 3, 0, y + ZONE_ROW, s, (t->flags & (FLAG_ADC_ERR | FLAG_AIR_ERR)) ? COLOR_ORANGE : COLOR_WHITE,
        COLOR_BLACK, 1, COLS);

    seg(id + 4, 0, y + 2 * ZONE_ROW, v.pump_on ? "Bom ON" : "Bom OFF", v.pump_on ? COLOR_GREEN : COLOR_GREY,
        COLOR_BLACK, 1, 8);
    bool fb = t->node_mode == MODE_FALLBACK;
    seg(id + 5, 8, y + 2 * ZONE_ROW, fb ? "FALLBACK" : "NORMAL", fb ? COLOR_ORANGE : COLOR_WHITE, COLOR_BLACK, 1, 9);
    seg(id + 6, 17, y + 2 * ZONE_ROW, (t->flags & FLAG_COOLDOWN) ? "NGHI" : "", COLOR_YELLOW, COLOR_BLACK, 1, 5);

    // Nút vừa tự khởi động lại (không phải cấp nguồn): thường do sụt nguồn khi bơm chạy
    s[0] = 0;
    if (v.boot_reason > 1 && v.boot_age_s < RESET_SHOW_S) {
        fmt_age(a, sizeof(a), v.boot_age_s);
        snprintf(s, sizeof(s), "RESET %s%s %s", reset_reason_name(v.boot_reason), v.boot_pump_on ? "+BOM" : "", a);
    }
    seg(id + 7, 23, y + 2 * ZONE_ROW, s, COLOR_RED, COLOR_BLACK, 1, COLS - 23);
}

static void draw_footer(void)
{
    last_ack_t a;
    cmd_last_ack(&a);
    char s[64], age[12];
    uint16_t color = COLOR_GREY;
    if (a.valid) {
        fmt_age(age, sizeof(age), (now_ms() - a.at_ms) / 1000);
        snprintf(s, sizeof(s), "Lenh: Z%u #%u -> %s (%s)", a.zone, a.seq, a.status, age);
        color = strcmp(a.status, "ok") == 0 ? COLOR_GREEN : COLOR_ORANGE;
    } else {
        snprintf(s, sizeof(s), TOUCH_ENABLED ? "Cham vao zone de dieu khien" : "Lenh: chua co");
    }
    seg(3 + NUM_ZONES * 8, 0, FOOTER_Y, s, color, COLOR_BLACK, 1, COLS);
}

static void draw_main(void)
{
    draw_header();
    for (int z = 1; z <= NUM_ZONES; z++) draw_zone(z);
    draw_footer();
}

// ===== Màn điều khiển zone =====

static void draw_button(int i, bool enabled, bool pressed)
{
    const button_t *b = &BTNS[i];
    uint16_t bg, fg;
    if (!enabled) bg = COLOR_DARK, fg = COLOR_GREY;
    else if (pressed) bg = COLOR_WHITE, fg = COLOR_BLACK;
    else if (b->dur_s == 0) bg = COLOR_RED, fg = COLOR_WHITE;
    else bg = COLOR_GREEN, fg = COLOR_BLACK;
    lcd_fill(b->x, b->y, b->w, b->h, bg);
    int tw = (int)strlen(b->label) * CHAR_W * 2;
    lcd_text(b->x + (b->w - tw) / 2, b->y + (b->h - 2 * FONT_ROW) / 2, b->label, fg, bg, 2, 0);
}

static void set_note(const char *s)
{
    note = s;
    pend_seq = 0;
    cache[SEG_STATUS].drawn = false;  // vẽ lại dù chữ trùng
}

static void open_screen(int s)
{
    screen = s;
    memset(cache, 0, sizeof(cache));
    pressed_btn = -1;
    btn_enabled = -1;
    lcd_fill(0, 0, LCD_W, LCD_H, COLOR_BLACK);
    if (s == 0) {
        draw_static();
        return;
    }
    set_note("Chon thoi gian tuoi (bo qua nghi)");
    char t[16];
    snprintf(t, sizeof(t), "< ZONE %d", s);
    lcd_fill(0, 0, LCD_W, CTRL_HEADER_H, COLOR_BLUE);
    lcd_text(8, 4, t, COLOR_WHITE, COLOR_BLUE, 2, 0);
}

static const char *ack_text(const char *status)
{
    if (strcmp(status, "ok") == 0) return "OK";
    if (strcmp(status, "timeout") == 0) return "nut khong phan hoi";
    if (strcmp(status, "rej_busy") == 0) return "nut dang ban";
    if (strcmp(status, "rej_invalid") == 0) return "vuot gioi han max";
    if (strcmp(status, "rej_cooldown") == 0) return "dang nghi";
    return status;
}

static void draw_ctrl_status(int z)
{
    if (!pend_seq) {
        if (note) seg(SEG_STATUS, 0, CTRL_STATUS_Y, note, COLOR_GREY, COLOR_BLACK, 1, COLS);
        return;
    }
    last_ack_t ack;
    cmd_last_ack(&ack);
    if (!ack.valid || ack.zone != z || ack.seq != pend_seq) {
        seg(SEG_STATUS, 0, CTRL_STATUS_Y, "Dang gui lenh...", COLOR_YELLOW, COLOR_BLACK, 1, COLS);
        return;
    }
    bool ok = strcmp(ack.status, "ok") == 0;
    char s[48];
    if (pend_dur) snprintf(s, sizeof(s), "Z%d tuoi %us: %s", z, pend_dur, ack_text(ack.status));
    else snprintf(s, sizeof(s), "Z%d dung tuoi: %s", z, ack_text(ack.status));
    if (ok) {
        water_zone = z;
        water_end_ms = pend_dur ? ack.at_ms + pend_dur * 1000u : 0;
    }
    pend_seq = 0;
    note = NULL;  // giữ kết quả trên màn đến lần bấm sau
    seg(SEG_STATUS, 0, CTRL_STATUS_Y, s, ok ? COLOR_GREEN : COLOR_ORANGE, COLOR_BLACK, 1, COLS);
}

static void draw_ctrl(void)
{
    int z = screen;
    zone_view_t v;
    uplink_zone_view(z, &v);
    char s[64], a[12];

    const char *st;
    uint16_t color;
    if (!v.configured) st = "CHUA CO MAC", color = COLOR_GREY;
    else if (v.online) st = "ONLINE", color = COLOR_GREEN;
    else if (!v.has_tel) st = "CHO DU LIEU", color = COLOR_YELLOW;
    else st = "OFFLINE", color = COLOR_RED;
    snprintf(s, sizeof(s), "%11s", st);
    seg(0, COLS - 12, 12, s, color, COLOR_BLUE, 1, 11);

    if (v.has_tel) {
        const msg_telemetry_t *t = &v.tel;
        char soil[16], air[24];
        if (t->flags & FLAG_ADC_ERR) snprintf(soil, sizeof(soil), "Dat LOI  ");
        else snprintf(soil, sizeof(soil), "Dat %4.1f%%", t->soil_x10 / 10.0f);
        if (t->flags & FLAG_AIR_ERR) snprintf(air, sizeof(air), "DHT22 LOI");
        else snprintf(air, sizeof(air), "T %4.1fC  H %4.1f%%", t->temp_x100 / 100.0f, t->hum_x100 / 100.0f);
        snprintf(s, sizeof(s), "%s  %s", soil, air);
        seg(1, 0, 46, s, (t->flags & (FLAG_ADC_ERR | FLAG_AIR_ERR)) ? COLOR_ORANGE : COLOR_WHITE, COLOR_BLACK, 1,
            COLS);
        bool fb = t->node_mode == MODE_FALLBACK;
        seg(3, 17, 66, fb ? "FALLBACK" : "NORMAL", fb ? COLOR_ORANGE : COLOR_WHITE, COLOR_BLACK, 1, 9);
        fmt_age(a, sizeof(a), v.age_s);
        snprintf(s, sizeof(s), "%ddBm %s", v.rssi, a);
        seg(4, 27, 66, s, COLOR_GREY, COLOR_BLACK, 1, 13);
    } else {
        seg(1, 0, 46, "Chua co du lieu tu nut", COLOR_GREY, COLOR_BLACK, 1, COLS);
        seg(3, 17, 66, "", COLOR_WHITE, COLOR_BLACK, 1, 9);
        seg(4, 27, 66, "", COLOR_WHITE, COLOR_BLACK, 1, 13);
    }

    uint32_t now = now_ms();
    if (v.pump_on && water_zone == z && (int32_t)(water_end_ms - now) > 0)
        snprintf(s, sizeof(s), "Bom ON  con %lus", (unsigned long)((water_end_ms - now + 999) / 1000));
    else
        snprintf(s, sizeof(s), v.pump_on ? "Bom ON" : "Bom OFF");
    seg(2, 0, 66, s, v.pump_on ? COLOR_GREEN : COLOR_GREY, COLOR_BLACK, 1, 17);

    int en = v.configured && v.online;
    if (en != btn_enabled) {
        for (int i = 0; i < NUM_BTNS; i++) draw_button(i, en, false);
        btn_enabled = en;
        pressed_btn = -1;
    }
    draw_ctrl_status(z);
    if (v.boot_pump_on && v.boot_reason > 1 && v.boot_age_s < 60) {
        snprintf(s, sizeof(s), "Nut reset (%s) khi bom dang chay!", reset_reason_name(v.boot_reason));
        seg(SEG_STATUS, 0, CTRL_STATUS_Y, s, COLOR_RED, COLOR_BLACK, 1, COLS);
        note = NULL;
    }
}

// ===== Cảm ứng =====

static void on_press(int x, int y)
{
    if (screen == 0) {
        for (int z = 1; z <= NUM_ZONES; z++) {
            int top = ZONE_Y0 - 4 + (z - 1) * ZONE_H;
            if (y >= top && y < top + ZONE_H) {
                open_screen(z);
                return;
            }
        }
        return;
    }
    if (y < CTRL_HEADER_H) {
        open_screen(0);
        return;
    }
    for (int i = 0; i < NUM_BTNS; i++) {
        const button_t *b = &BTNS[i];
        if (x < b->x || x >= b->x + b->w || y < b->y || y >= b->y + b->h) continue;
        if (btn_enabled != 1) {
            set_note("Nut chua online, khong gui duoc");
            return;
        }
        draw_button(i, true, true);
        pressed_btn = i;
        uint16_t seq = cmd_local((uint8_t)screen, b->dur_s);
        if (!seq) {
            set_note("Hang doi lenh day, thu lai");
            return;
        }
        pend_seq = seq;
        pend_dur = b->dur_s;
        return;
    }
}

static void on_release(void)
{
    if (pressed_btn >= 0 && screen != 0) draw_button(pressed_btn, btn_enabled == 1, false);
    pressed_btn = -1;
}

static void display_task(void *arg)
{
    if (lcd_init() != ESP_OK) {
        ESP_LOGE(TAG, "khoi tao man hinh loi");
        vTaskDelete(NULL);
    }
    bool has_touch = false;
#if TOUCH_ENABLED
    has_touch = touch_init() == ESP_OK;
    if (!has_touch) ESP_LOGE(TAG, "khoi tao cam ung loi");
#endif
    open_screen(0);

    bool redraw = true, pressed = false;
    uint32_t last_draw = 0;
    int press_cnt = 0, release_cnt = 0;
    for (;;) {
        uint32_t now = now_ms();
        int x, y;
        if (has_touch && touch_read(&x, &y)) {
            release_cnt = 0;
            if (!pressed && ++press_cnt >= 2) {  // 2 lần đọc liên tiếp mới tính là chạm (lọc nhiễu)
                pressed = true;
                last_touch_ms = now;
                int ra, rb;
                touch_last_raw(&ra, &rb);
                ESP_LOGI(TAG, "touch raw=(%d,%d) -> (%d,%d)", ra, rb, x, y);
                on_press(x, y);
                redraw = true;
            }
        } else {
            press_cnt = 0;
            if (pressed && ++release_cnt >= 3) {  // nhả hẳn ~60 ms
                pressed = false;
                on_release();
            }
        }
#if TOUCH_DEBUG
        static uint32_t last_dbg;
        if (has_touch && now - last_dbg >= 500) {
            touch_debug_dump();
            last_dbg = now;
        }
#endif
        if (screen != 0 && !pressed && now - last_touch_ms > CTRL_IDLE_MS) {
            open_screen(0);
            redraw = true;
        }

        if (redraw || now - last_draw >= (screen ? CTRL_REFRESH_MS : LCD_REFRESH_MS)) {
            if (screen) draw_ctrl();
            else draw_main();
            last_draw = now;
            redraw = false;
        }
        vTaskDelay(pdMS_TO_TICKS(has_touch ? TOUCH_POLL_MS : LCD_REFRESH_MS));
    }
}

void display_start(void)
{
#if LCD_ENABLED
    _Static_assert(SEG_LINK < MAX_SEGS, "MAX_SEGS");
    xTaskCreatePinnedToCore(display_task, "display", 4096, NULL, 1, NULL, 0);
#endif
}
