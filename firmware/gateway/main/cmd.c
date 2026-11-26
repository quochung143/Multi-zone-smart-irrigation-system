// Gateway: lệnh JSON từ server (MQTT irr/z/{zone}/cmd) -> ESP-NOW có ACK/retry; heartbeat server
// (docs/DESIGN.md §4.3, docs/SERVER.md §3)
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_task_wdt.h"
#include "freertos/task.h"
#include "gw.h"

#define JSON_MAX 256
// seq của lệnh bấm trên màn gateway: 0xC000..0xFFFF, tách khỏi seq server cấp (đếm từ 1)
#define LOCAL_SEQ_BASE 0xC000
#define LOCAL_SEQ_MASK 0x3FFF

static const char *TAG = "cmd";

typedef struct {
    uint8_t  zone;
    uint16_t seq;
    uint8_t  len;
    uint8_t  data[16];
    bool     local;  // lệnh từ màn cảm ứng: không gửi ACK lên server (server không biết seq này)
} out_cmd_t;

static QueueHandle_t cmd_queue;

static volatile bool srv_online = false;   // irr/srv/status
static volatile bool server_seen = false;  // đã nhận ít nhất 1 time
static volatile uint32_t last_server_ms = 0;
static volatile uint32_t epoch_base = 0;
static volatile uint32_t epoch_base_ms = 0;

bool server_alive(void)
{
    return net_mqtt_connected() && srv_online && server_seen && now_ms() - last_server_ms < SERVER_TIMEOUT_MS;
}

uint32_t server_epoch_now(void)
{
    if (epoch_base == 0) return 0;
    return epoch_base + (now_ms() - epoch_base_ms) / 1000;
}

static const char *ack_name(uint8_t s)
{
    switch (s) {
    case ACK_OK:           return "ok";
    case ACK_REJ_COOLDOWN: return "rej_cooldown";
    case ACK_REJ_BUSY:     return "rej_busy";
    case ACK_REJ_INVALID:  return "rej_invalid";
    default:               return "unknown";
    }
}

static portMUX_TYPE ack_mux = portMUX_INITIALIZER_UNLOCKED;
static last_ack_t last_ack;

static void emit_ack(uint8_t zone, uint16_t seq, const char *status, bool local)
{
    if (local) {
        ESP_LOGI(TAG, "Lenh tai cho Z%u #%u -> %s", zone, seq, status);
    } else {
        char line[80];
        snprintf(line, sizeof(line), "{\"t\":\"ack\",\"zone\":%u,\"seq\":%u,\"status\":\"%s\"}", zone, seq,
                 status);
        // QoS 0: ACK là kết quả tức thời, mất thì server tự báo no_ack. QoS 1 làm esp-mqtt gửi lại
        // ACK cũ nhiều lần sau mỗi lần nối lại broker.
        gw_publish(zone, "ack", line, 0, false);
    }

    last_ack_t a = {.valid = true, .zone = zone, .seq = seq, .at_ms = now_ms()};
    strlcpy(a.status, status, sizeof(a.status));
    taskENTER_CRITICAL(&ack_mux);
    last_ack = a;
    taskEXIT_CRITICAL(&ack_mux);
}

void cmd_last_ack(last_ack_t *out)
{
    taskENTER_CRITICAL(&ack_mux);
    *out = last_ack;
    taskEXIT_CRITICAL(&ack_mux);
}

static int json_int(const cJSON *obj, const char *key, int def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? v->valueint : def;
}

static double json_num(const cJSON *obj, const char *key, double def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

// Chuyển JSON thành out_cmd_t; false nếu không phải lệnh hợp lệ.
static bool build_command(const cJSON *doc, const char *t, out_cmd_t *out)
{
    int zone = json_int(doc, "zone", 0);
    int seq = json_int(doc, "seq", -1);
    if (zone < 1 || zone > NUM_ZONES || seq < 0 || seq > 0xFFFF) return false;
    out->zone = (uint8_t)zone;
    out->seq = (uint16_t)seq;

    if (strcmp(t, "cmd") == 0) {
        int dur = json_int(doc, "dur", 0);
        if (dur <= 0 || dur > 0xFFFF) return false;
        // "force": 1 hoặc true = người dùng tưới thủ công, nút bỏ qua cooldown
        const cJSON *f = cJSON_GetObjectItemCaseSensitive(doc, "force");
        bool force = cJSON_IsTrue(f) || (cJSON_IsNumber(f) && f->valueint != 0);
        msg_cmd_water_t m = {{MSG_CMD_WATER, out->zone, out->seq}, (uint16_t)dur, force ? CMD_FLAG_FORCE : 0};
        memcpy(out->data, &m, sizeof(m));
        out->len = sizeof(m);
    } else if (strcmp(t, "stop") == 0) {
        msg_cmd_stop_t m = {{MSG_CMD_STOP, out->zone, out->seq}};
        memcpy(out->data, &m, sizeof(m));
        out->len = sizeof(m);
    } else if (strcmp(t, "cfg") == 0) {
        double low = json_num(doc, "low", -1);
        int max_s = json_int(doc, "max", 0);
        int fb = json_int(doc, "fb", 0);
        if (low < 0 || low > 100 || max_s <= 0 || fb <= 0) return false;
        msg_config_t m = {{MSG_CONFIG, out->zone, out->seq},
                          (uint16_t)lround(low * 10.0), (uint16_t)max_s, (uint16_t)fb};
        memcpy(out->data, &m, sizeof(m));
        out->len = sizeof(m);
    } else {
        return false;
    }
    return true;
}

void cmd_on_server_status(bool online)
{
    srv_online = online;
}

void cmd_on_time(uint32_t epoch)
{
    last_server_ms = now_ms();
    server_seen = true;
    if (epoch > 0) {
        epoch_base = epoch;
        epoch_base_ms = now_ms();
    }
}

// Chống lệnh trễ/lặp khi MQTT chập chờn (broker gửi lại bản QoS 1 sau khi nối lại):
// - lệnh cmd/stop có "ts" (epoch server) cũ hơn CMD_MAX_AGE_S thì bỏ, ACK "expired"
// - lệnh trùng (zone, seq) vừa xử lý thì bỏ hẳn, không thực thi lại, không ACK lại
#define RECENT_N 8
static struct {
    uint8_t  zone;
    uint16_t seq;
} recent[RECENT_N];
static int recent_pos;

static bool seen_recently(uint8_t zone, uint16_t seq)
{
    for (int i = 0; i < RECENT_N; i++)
        if (recent[i].zone == zone && recent[i].seq == seq) return true;
    recent[recent_pos].zone = zone;
    recent[recent_pos].seq = seq;
    recent_pos = (recent_pos + 1) % RECENT_N;
    return false;
}

// Tuổi lệnh theo đồng hồ server; -1 nếu không biết (lệnh không có ts hoặc gateway chưa đồng bộ giờ)
static long command_age_s(const cJSON *doc)
{
    double ts = json_num(doc, "ts", 0);
    uint32_t now = server_epoch_now();
    if (ts <= 0 || now == 0) return -1;
    return (long)now - (long)ts;
}

// Gọi từ task MQTT: irr/srv/time ({"t":"time","epoch":...}) hoặc irr/z/{zone}/cmd (cmd | stop | cfg)
void cmd_handle_json(const char *json, int len)
{
    char buf[JSON_MAX];
    if (len <= 0 || len >= (int)sizeof(buf)) return;
    memcpy(buf, json, len);
    buf[len] = '\0';

    cJSON *doc = cJSON_Parse(buf);
    if (!doc) {
        ESP_LOGW(TAG, "JSON loi: %s", buf);
        return;
    }
    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(doc, "t");
    const char *t = cJSON_IsString(jt) ? jt->valuestring : "";
    if (strcmp(t, "time") == 0) {
        double epoch = json_num(doc, "epoch", 0);
        cmd_on_time(epoch > 0 ? (uint32_t)epoch : 0);
    } else if (strcmp(t, "ping") != 0) {
        out_cmd_t cmd;
        long age = command_age_s(doc);
        if (!build_command(doc, t, &cmd)) {
            ESP_LOGW(TAG, "Lenh khong hop le: %s", buf);
        } else if (seen_recently(cmd.zone, cmd.seq)) {
            ESP_LOGW(TAG, "Bo lenh lap Z%u #%u", cmd.zone, cmd.seq);
        } else if (strcmp(t, "cfg") != 0 && age > CMD_MAX_AGE_S) {
            ESP_LOGW(TAG, "Bo lenh tre Z%u #%u (%s, %ld s)", cmd.zone, cmd.seq, t, age);
            emit_ack(cmd.zone, cmd.seq, "expired", false);
        } else if (xQueueSend(cmd_queue, &cmd, 0) != pdTRUE) {
            emit_ack(cmd.zone, cmd.seq, "busy", false);
        }
    }
    cJSON_Delete(doc);
}

// Gửi lệnh, chờ ACK đúng seq trong CMD_ACK_TIMEOUT_MS, thử tối đa CMD_RETRY_MAX lần.
static const char *deliver(const out_cmd_t *cmd)
{
    node_ack_t ack;
    while (xQueueReceive(g_ack_queue, &ack, 0) == pdTRUE) {}  // bỏ ACK cũ đến muộn

    for (int attempt = 0; attempt < CMD_RETRY_MAX; attempt++) {
        gw_send(cmd->zone, cmd->data, cmd->len);
        uint32_t deadline = now_ms() + CMD_ACK_TIMEOUT_MS;
        for (;;) {
            int32_t remaining = (int32_t)(deadline - now_ms());
            if (remaining <= 0) break;
            if (xQueueReceive(g_ack_queue, &ack, pdMS_TO_TICKS(remaining)) == pdTRUE &&
                ack.zone == cmd->zone && ack.ack_seq == cmd->seq)
                return ack_name(ack.status);
        }
    }
    return "timeout";
}

static void cmd_task(void *arg)
{
    esp_task_wdt_add(NULL);
    for (;;) {
        esp_task_wdt_reset();
        out_cmd_t cmd;
        if (xQueueReceive(cmd_queue, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
        emit_ack(cmd.zone, cmd.seq, deliver(&cmd), cmd.local);
    }
}

// Lệnh bấm trên màn cảm ứng. Tưới luôn có cờ FORCE (người dùng đứng tại chỗ, bỏ qua cooldown),
// nút vẫn giữ giới hạn pump_max_s. Bơm chạy/dừng vẫn lên server qua PUMP_EVENT (src=force).
static uint16_t local_seq;

uint16_t cmd_local(uint8_t zone, uint16_t dur_s)
{
    if (zone < 1 || zone > NUM_ZONES) return 0;
    local_seq = (local_seq + 1) & LOCAL_SEQ_MASK;
    out_cmd_t c = {.zone = zone, .seq = LOCAL_SEQ_BASE | local_seq, .local = true};
    if (dur_s > 0) {
        msg_cmd_water_t m = {{MSG_CMD_WATER, zone, c.seq}, dur_s, CMD_FLAG_FORCE};
        memcpy(c.data, &m, sizeof(m));
        c.len = sizeof(m);
    } else {
        msg_cmd_stop_t m = {{MSG_CMD_STOP, zone, c.seq}};
        memcpy(c.data, &m, sizeof(m));
        c.len = sizeof(m);
    }
    if (xQueueSend(cmd_queue, &c, 0) != pdTRUE) return 0;
    return c.seq;
}

void cmd_init(void)
{
    cmd_queue = xQueueCreate(8, sizeof(out_cmd_t));
    // Bắt đầu ngẫu nhiên: nút bỏ qua lệnh trùng seq lệnh trước, khởi động lại gateway không được lặp seq cũ
    local_seq = esp_random() & LOCAL_SEQ_MASK;
}

void cmd_start_tasks(void)
{
    xTaskCreatePinnedToCore(cmd_task, "cmd", 3072, NULL, 4, NULL, 1);
}
