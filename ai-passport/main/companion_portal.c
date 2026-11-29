// main/companion_portal.c —— 见头文件注释。
#include "companion_portal.h"

#include <stdio.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "companion_config.h"
#include "companion_net.h"
#include "companion_portal_page.h"
#include "companion_proto.h"

static const char *TAG = "companion_portal";

#define PORTAL_IP_STR    "192.168.4.1"
#define AP_CHANNEL       1
#define AP_MAX_CONN      4
// 开放热点:手机曾缓存开放配置可直连。注意别再从 Mac/常用机主动加入此热点,
// 否则系统会记住并自动抢连导致断网。
#define SCAN_MAX_APS     16
#define SCAN_CACHE_MS    10000
#define SCAN_JSON_CAP    2048 // 16 AP × 转义后最坏 ~120B
#define POST_BODY_MAX    768
#define DNS_TASK_STACK   3072
#define RESTART_DELAY_US (1000 * 1000)

static httpd_handle_t s_httpd;
static TaskHandle_t s_dns_task;
static StaticTask_t s_dns_tcb;
static StackType_t s_dns_stack[DNS_TASK_STACK / sizeof(StackType_t)];
static volatile bool s_dns_stop;
static bool s_active;
static esp_netif_t *s_ap_netif;
static esp_timer_handle_t s_restart_timer;

// 扫描后台任务:httpd 任务绝不被阻塞式扫描拖住(真机教训:扫描挂起会拖死整个门户)。
#define SCAN_TASK_STACK 4096
static TaskHandle_t s_scan_task;
static StaticTask_t s_scan_tcb;
static StackType_t s_scan_stack[SCAN_TASK_STACK / sizeof(StackType_t)];
static volatile bool s_scan_busy;

static char s_scan_cache[SCAN_JSON_CAP];
static int64_t s_scan_at;           // 缓存时刻(esp_timer,us)
static bool s_scan_valid;

// /api/info 与表单默认值(Portal 启动时从当前配置快照)。
static char s_info_name[COMPANION_NAME_MAX + 1];
static char s_info_url[COMPANION_URL_MAX + 1];
static char s_info_token[COMPANION_TOKEN_MAX + 1];

// ---------------------------------------------------------------------------
// 通配 DNS:任何查询都回答 A 记录 192.168.4.1(参考 IDF examples 精简实现)
// ---------------------------------------------------------------------------

// 跳过 DNS 报文里 qname 的名字段;返回越过名字的偏移,非法返回 -1。
static int dns_skip_name(const uint8_t *buf, int len, int off)
{
    while (off < len) {
        uint8_t l = buf[off];
        if (l == 0) return off + 1;
        if ((l & 0xC0) == 0xC0) return off + 2; // 压缩指针
        off += 1 + l;
    }
    return -1;
}

// 把查询报文改成应答:每问一条追加一个 A 记录指向 192.168.4.1。返回应答长度。
static int dns_answer(uint8_t *buf, int len)
{
    if (len < 12) return -1;
    uint16_t qdcount = ((uint16_t)buf[4] << 8) | buf[5];
    if (qdcount == 0 || qdcount > 8) return -1;

    int off = 12;
    for (int q = 0; q < (int)qdcount; q++) {
        int next = dns_skip_name(buf, len, off);
        if (next < 0 || next + 4 > len) return -1;
        off = next + 4; // + QTYPE/QCLASS
    }

    // 头部:标准应答,无差错;回答数 = 提问数
    buf[2] = 0x81;
    buf[3] = 0x80;
    buf[7] = buf[5]; // ANCOUNT = QDCOUNT

    static const uint8_t ANSWER[] = {
        0xC0, 0x0C,             // NAME = 指向第一个问题名
        0x00, 0x01,             // TYPE A
        0x00, 0x01,             // CLASS IN
        0x00, 0x00, 0x00, 0x3C, // TTL 60s
        0x00, 0x04,             // RDLENGTH
        192, 168, 4, 1,
    };
    for (int q = 0; q < (int)qdcount; q++) {
        if (off + (int)sizeof(ANSWER) > 512) return -1;
        memcpy(buf + off, ANSWER, sizeof(ANSWER));
        off += sizeof(ANSWER);
    }
    return off;
}

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket 创建失败");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind 失败");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    // 接收超时 200ms,便于轮询停止标志。
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    while (!s_dns_stop) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (len <= 0) continue;
        int rlen = dns_answer(buf, len);
        if (rlen > 0) {
            sendto(sock, buf, (size_t)rlen, 0, (struct sockaddr *)&from, from_len);
        }
    }
    close(sock);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------------------
// HTTP 处理
// ---------------------------------------------------------------------------

static esp_err_t redirect_to_root(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" PORTAL_IP_STR "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t redirect_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    return redirect_to_root(req);
}

// iOS/macOS captive 探针:返回 "Success" 告诉系统"无需登录",系统即不再拦截,
// 浏览器可正常访问 http://192.168.4.1/(解决"页面空白"——探针被 302 时 CNA 卡死)。
static esp_err_t handler_apple_success(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>",
                    HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// Android/Windows 探针:返回各自期望的"已联网"标识。
static esp_err_t handler_android_204(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handler_ncsi(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Microsoft Connect Test", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t handler_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, COMPANION_PORTAL_PAGE, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// {"name":"..","mac":"..","fw":"..","server_url":"..","device_token":".."}
static esp_err_t handler_info(httpd_req_t *req)
{
    uint8_t mac[6] = { 0 };
    esp_wifi_get_mac(WIFI_IF_STA, mac);

    char esc_name[COMPANION_NAME_MAX * 6 + 1];
    char esc_url[COMPANION_URL_MAX * 6 + 1];
    char esc_token[COMPANION_TOKEN_MAX * 6 + 1];
    char body[896];
    if (companion_provision_json_escape(esc_name, sizeof(esc_name), s_info_name) < 0 ||
        companion_provision_json_escape(esc_url, sizeof(esc_url), s_info_url) < 0 ||
        companion_provision_json_escape(esc_token, sizeof(esc_token), s_info_token) < 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "escape");
        return ESP_FAIL;
    }
    int n = snprintf(body, sizeof(body),
                     "{\"name\":\"%s\",\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
                     "\"fw\":\"0.1.0\",\"server_url\":\"%s\",\"device_token\":\"%s\"}",
                     esc_name, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                     esc_url, esc_token);
    if (n < 0 || (size_t)n >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "too long");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, body, n);
    return ESP_OK;
}

// 后台扫描任务:在自己的上下文里做阻塞扫描,结果进缓存。
// 门户停止时置 s_active=false,任务完成当前扫描后自行退出。
static void scan_task(void *arg)
{
    (void)arg;
    while (s_active) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY); // 等 handler/启动流程触发
        if (!s_active) break;
        ESP_LOGI(TAG, "开始 Wi-Fi 扫描…");
        wifi_ap_record_t *recs = malloc(SCAN_MAX_APS * sizeof(wifi_ap_record_t));
        if (!recs) {
            s_scan_busy = false;
            continue;
        }
        esp_err_t err = esp_wifi_scan_start(NULL, true); // 阻塞 ~1-3s,在本任务内安全
        uint16_t count = SCAN_MAX_APS;
        if (err == ESP_OK) err = esp_wifi_scan_get_ap_records(&count, recs);
        if (err != ESP_OK) {
            free(recs);
            ESP_LOGW(TAG, "扫描失败: %s", esp_err_to_name(err));
            s_scan_busy = false;
            continue;
        }
        ESP_LOGI(TAG, "扫描完成: %u 个 AP", (unsigned)count);

        companion_ap_t aps[SCAN_MAX_APS];
        for (uint16_t i = 0; i < count; i++) {
            // 扫描到的 SSID 不保证 UTF-8 合法/ NUL 终止:按原始字节拷贝并补 NUL。
            memcpy(aps[i].ssid, recs[i].ssid, COMPANION_SSID_MAX);
            aps[i].ssid[COMPANION_SSID_MAX] = '\0';
            aps[i].rssi = recs[i].rssi;
            aps[i].auth = recs[i].authmode != WIFI_AUTH_OPEN ? 1 : 0;
        }
        free(recs);
        companion_provision_sort_aps(aps, count);
        // 返回值是 JSON 长度(>0 为成功,-1 为失败)——别拿 ==0 当成功,否则缓存永远无效。
        if (companion_provision_scan_json(s_scan_cache, sizeof(s_scan_cache), aps, count) > 0) {
            s_scan_at = esp_timer_get_time();
            s_scan_valid = true;
        }
        s_scan_busy = false;
    }
    s_scan_task = NULL;
    vTaskDelete(NULL);
}

static esp_err_t handler_scan(httpd_req_t *req)
{
    int64_t now = esp_timer_get_time();
    if (s_scan_valid && now - s_scan_at < (int64_t)SCAN_CACHE_MS * 1000) {
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        httpd_resp_send(req, s_scan_cache, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    // 缓存过期:触发后台扫描,立即应答"扫描中",页面轮询重试。
    if (!s_scan_busy && s_scan_task) {
        s_scan_busy = true;
        xTaskNotifyGive(s_scan_task);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, "{\"scanning\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void restart_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "配置已保存,重启进入 STA 模式");
    esp_restart();
}

static esp_err_t handler_config(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > POST_BODY_MAX) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad length");
        return ESP_FAIL;
    }
    char body[POST_BODY_MAX + 1];
    size_t got = 0;
    while (got < (size_t)req->content_len) {
        int n = httpd_req_recv(req, body + got, (size_t)req->content_len - got);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
            return ESP_FAIL;
        }
        got += (size_t)n;
    }
    body[got] = '\0';

    // 以当前配置为底,逐项覆盖;缺省字段保持现值。
    companion_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.server_url, s_info_url);
    strcpy(cfg.device_token, s_info_token);
    strcpy(cfg.device_name, s_info_name);

    char val[COMPANION_URL_MAX + 1];
    if (!companion_proto_get_string(body, got, "ssid", val, sizeof(val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "{\"ok\":false,\"error\":\"缺少 ssid\"}");
        return ESP_FAIL;
    }
    companion_config_set(&cfg, COMPANION_FIELD_WIFI_SSID, val);
    if (companion_proto_get_string(body, got, "psk", val, sizeof(val))) {
        companion_config_set(&cfg, COMPANION_FIELD_WIFI_PSK, val);
    }
    if (companion_proto_get_string(body, got, "server_url", val, sizeof(val)) && val[0]) {
        companion_config_set(&cfg, COMPANION_FIELD_SERVER_URL, val);
    }
    if (companion_proto_get_string(body, got, "device_token", val, sizeof(val))) {
        companion_config_set(&cfg, COMPANION_FIELD_DEVICE_TOKEN, val);
    }
    if (companion_proto_get_string(body, got, "device_name", val, sizeof(val))) {
        companion_config_set(&cfg, COMPANION_FIELD_DEVICE_NAME, val);
    }

    char err_text[64];
    if (!companion_config_validate(&cfg, err_text, sizeof(err_text))) {
        char resp[160];
        char esc[80];
        companion_provision_json_escape(esc, sizeof(esc), err_text);
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", esc);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    esp_err_t err = companion_config_save(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS 保存失败: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);

    // 延迟重启:让应答先送出去。
    if (s_restart_timer) {
        esp_timer_stop(s_restart_timer);
        esp_timer_start_once(s_restart_timer, RESTART_DELAY_US);
    }
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// 启动 / 停止
// ---------------------------------------------------------------------------

static esp_err_t http_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 12;
    config.lru_purge_enable = true;
    config.stack_size = 8192; // 默认 4096 放不下 handler 的转义缓冲,真机上会被挤爆
    config.uri_match_fn = httpd_uri_match_wildcard; // 支持 /generate_204* 这类通配探针

    esp_err_t err = httpd_start(&s_httpd, &config);
    if (err != ESP_OK) return err;

    const httpd_uri_t index_uri = { "/", HTTP_GET, handler_index, NULL };
    const httpd_uri_t info_uri = { "/api/info", HTTP_GET, handler_info, NULL };
    const httpd_uri_t scan_uri = { "/api/scan", HTTP_GET, handler_scan, NULL };
    const httpd_uri_t config_uri = { "/api/config", HTTP_POST, handler_config, NULL };
    httpd_register_uri_handler(s_httpd, &index_uri);
    httpd_register_uri_handler(s_httpd, &info_uri);
    httpd_register_uri_handler(s_httpd, &scan_uri);
    httpd_register_uri_handler(s_httpd, &config_uri);

    // captive 探针:回"已联网"标识,系统就不会拦截网络/弹登录窗,用户直接开浏览器。
    const httpd_uri_t apple_uri = { "/hotspot-detect.html", HTTP_GET, handler_apple_success, NULL };
    const httpd_uri_t apple2_uri = { "/library/test/success.html", HTTP_GET, handler_apple_success, NULL };
    const httpd_uri_t android_uri = { "/generate_204*", HTTP_GET, handler_android_204, NULL };
    const httpd_uri_t ncsi_uri = { "/ncsi.txt", HTTP_GET, handler_ncsi, NULL };
    const httpd_uri_t conn_uri = { "/connecttest.txt", HTTP_GET, handler_ncsi, NULL };
    httpd_register_uri_handler(s_httpd, &apple_uri);
    httpd_register_uri_handler(s_httpd, &apple2_uri);
    httpd_register_uri_handler(s_httpd, &android_uri);
    httpd_register_uri_handler(s_httpd, &ncsi_uri);
    httpd_register_uri_handler(s_httpd, &conn_uri);
    // 其余路径一律重定向到首页(captive portal 兜底)。
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, redirect_404);
    return ESP_OK;
}

esp_err_t companion_portal_start(const companion_config_t *cfg, char *ap_ssid_out,
                                 size_t ap_ssid_cap)
{
    if (s_active) return ESP_OK;
    ESP_LOGI(TAG, "portal: 步骤1 配置快照");

    // 表单默认值快照(/api/info 与 POST 缺省沿用)
    strlcpy(s_info_name, cfg ? cfg->device_name : "", sizeof(s_info_name));
    strlcpy(s_info_url, cfg ? cfg->server_url : "", sizeof(s_info_url));
    strlcpy(s_info_token, cfg ? cfg->device_token : "", sizeof(s_info_token));

    // 延迟重启定时器(保存成功后 ~1s 重启)
    const esp_timer_create_args_t timer_args = {
        .callback = restart_timer_cb,
        .name = "portal_rst",
        .dispatch_method = ESP_TIMER_TASK,
    };
    if (!s_restart_timer &&
        esp_timer_create(&timer_args, &s_restart_timer) != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }

    // AP netif(一次性创建)
    ESP_LOGI(TAG, "portal: 步骤2 创建 AP netif");
    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if (!s_ap_netif) return ESP_ERR_NO_MEM;
    }

    // 热点名:MAC 后 4 位 hex(读 efuse 的 softAP MAC,无需 Wi-Fi 已启动)
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char ap_ssid[32];
    snprintf(ap_ssid, sizeof(ap_ssid), "FoloToy-Companion-%02X%02X", mac[4], mac[5]);

    wifi_config_t ap = {
        .ap = {
            .channel = AP_CHANNEL,
            .authmode = WIFI_AUTH_OPEN, // 开放网络,手机旧缓存可直接命中
            .max_connection = AP_MAX_CONN,
            .beacon_interval = 100,
        },
    };
    strlcpy((char *)ap.ap.ssid, ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(ap_ssid);

    ESP_LOGI(TAG, "portal: 步骤3 配置 AP");
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) goto fail;
    ESP_LOGI(TAG, "portal: 步骤4 切换 APSTA 模式");
    err = companion_net_wifi_mode(WIFI_MODE_APSTA); // AP+STA 共存:扫描走 STA 接口
    if (err != ESP_OK) goto fail;

    // DNS 任务(静态栈)
    ESP_LOGI(TAG, "portal: 步骤5 DNS 任务");
    if (!s_dns_task) {
        s_dns_stop = false;
        s_dns_task = xTaskCreateStatic(dns_task, "comp_dns",
                                       DNS_TASK_STACK / sizeof(StackType_t), NULL,
                                       4, s_dns_stack, &s_dns_tcb);
        if (!s_dns_task) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
    }

    ESP_LOGI(TAG, "portal: 步骤6 HTTP 服务");
    err = http_start();
    if (err != ESP_OK) goto fail;

    // 先置位再建任务:scan_task 主循环以 s_active 为存活条件,顺序反了会即刻退出。
    s_active = true;

    // 后台扫描任务(静态栈),并立即预热一次缓存,首个 /api/scan 大概率直接命中。
    if (!s_scan_task) {
        s_scan_task = xTaskCreateStatic(scan_task, "comp_scan",
                                        SCAN_TASK_STACK / sizeof(StackType_t), NULL,
                                        4, s_scan_stack, &s_scan_tcb);
        if (!s_scan_task) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
    }
    s_scan_busy = true;
    xTaskNotifyGive(s_scan_task);
    if (ap_ssid_out) {
        strlcpy(ap_ssid_out, ap_ssid, ap_ssid_cap);
    }
    ESP_LOGI(TAG, "配网门户已启动: 热点 %s,浏览器打开 http://%s/", ap_ssid, PORTAL_IP_STR);
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "门户启动失败: %s", esp_err_to_name(err));
    return err;
}

void companion_portal_stop(void)
{
    if (!s_active) return;
    s_active = false;
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    if (s_dns_task) {
        s_dns_stop = true; // 任务自行 close + vTaskDelete
    }
    if (s_scan_task) {
        xTaskNotifyGive(s_scan_task); // 唤醒等待中的任务去看到 s_active=false
        // 任务可能正在阻塞扫描(最坏 ~3s),等它自行退出
        for (int i = 0; i < 70 && s_scan_task; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (s_scan_task) {
            ESP_LOGW(TAG, "扫描任务退出超时,强制删除");
            vTaskDelete(s_scan_task);
            s_scan_task = NULL;
        }
    }
    s_scan_valid = false;
    ESP_LOGI(TAG, "配网门户已停止");
}

bool companion_portal_active(void)
{
    return s_active;
}
