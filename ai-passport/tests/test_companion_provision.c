// tests/test_companion_provision.c —— 配网纯逻辑宿主测试:
// 配置校验规则、字段读写与 NVS 键映射、扫描排序与 JSON 构建。
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "companion_provision.h"
#include "companion_proto.h"

int main(void)
{
    char err[64];

    // ---- 校验:合法配置(全开 + 最小)----
    companion_config_t cfg = { 0 };
    strcpy(cfg.wifi_ssid, "HomeWiFi");
    strcpy(cfg.wifi_psk, "12345678");
    strcpy(cfg.server_url, "ws://192.168.1.100:8100/ws/device");
    strcpy(cfg.device_token, "dev-token");
    strcpy(cfg.device_name, "小伴");
    assert(companion_config_validate(&cfg, err, sizeof(err)) == true);

    strcpy(cfg.wifi_psk, ""); // 开放网络:密码可为空
    strcpy(cfg.device_token, "");
    strcpy(cfg.device_name, "");
    strcpy(cfg.server_url, "wss://example.com/ws/device");
    assert(companion_config_validate(&cfg, err, sizeof(err)) == true);

    // ---- 校验:坏消息 ----
    companion_config_t bad = { 0 };
    assert(companion_config_validate(&bad, err, sizeof(err)) == false); // 空 SSID
    assert(strstr(err, "1~32") != NULL);
    // 注:SSID>32 的校验分支无法经定长结构体触达(写入即被 set 拒绝),属纵深防御。

    strcpy(bad.wifi_ssid, "ok");
    strcpy(bad.wifi_psk, "1234567"); // 7 字节:非 0/8..63
    assert(companion_config_validate(&bad, err, sizeof(err)) == false);
    assert(strstr(err, "8~63") != NULL);

    strcpy(bad.wifi_psk, "12345678");
    strcpy(bad.server_url, "http://x.com"); // 非 ws/wss
    assert(companion_config_validate(&bad, err, sizeof(err)) == false);
    assert(strstr(err, "ws://") != NULL);
    strcpy(bad.server_url, "ws://"); // 只有前缀
    assert(companion_config_validate(&bad, err, sizeof(err)) == false);
    strcpy(bad.server_url, "wss://"); // 只有前缀
    assert(companion_config_validate(&bad, err, sizeof(err)) == false);
    strcpy(bad.server_url, "ws://h"); // 最短合法
    assert(companion_config_validate(&bad, NULL, 0) == true); // err 可空

    // ---- 字段读写 + NVS 键映射 ----
    assert(COMPANION_FIELD_COUNT == 5);
    const char *expect_keys[COMPANION_FIELD_COUNT] = {
        "wifi_ssid", "wifi_psk", "server_url", "device_token", "device_name",
    };
    const size_t expect_max[COMPANION_FIELD_COUNT] = { 32, 63, 127, 64, 32 };
    for (int i = 0; i < COMPANION_FIELD_COUNT; i++) {
        const companion_field_meta_t *m = companion_provision_field_meta((companion_field_t)i);
        assert(m && strcmp(m->nvs_key, expect_keys[i]) == 0 && m->max_len == expect_max[i]);

        assert(companion_config_set(&cfg, (companion_field_t)i, "xyz") == true);
        assert(strcmp(companion_config_get(&cfg, (companion_field_t)i), "xyz") == 0);
        // 超长拒绝且不改动原值
        char over[160];
        memset(over, 'z', expect_max[i] + 1);
        over[expect_max[i] + 1] = '\0';
        assert(companion_config_set(&cfg, (companion_field_t)i, over) == false);
        assert(strcmp(companion_config_get(&cfg, (companion_field_t)i), "xyz") == 0);
        // 边界:恰好 max_len 可写入
        char exact[160];
        memset(exact, 'y', expect_max[i]);
        exact[expect_max[i]] = '\0';
        assert(companion_config_set(&cfg, (companion_field_t)i, exact) == true);
        assert(strlen(companion_config_get(&cfg, (companion_field_t)i)) == expect_max[i]);
    }
    assert(companion_provision_field_meta(COMPANION_FIELD_COUNT) == NULL);
    assert(companion_config_get(&cfg, COMPANION_FIELD_COUNT) == NULL);
    assert(companion_config_set(&cfg, COMPANION_FIELD_COUNT, "x") == false);

    // ---- 扫描排序:rssi 降序 ----
    companion_ap_t aps[4] = {
        { "weak", -82, 1 },
        { "strong", -41, 1 },
        { "mid", -60, 0 },
        { "best", -38, 1 },
    };
    companion_provision_sort_aps(aps, 4);
    assert(strcmp(aps[0].ssid, "best") == 0 && aps[0].rssi == -38);
    assert(strcmp(aps[1].ssid, "strong") == 0);
    assert(strcmp(aps[2].ssid, "mid") == 0);
    assert(strcmp(aps[3].ssid, "weak") == 0);

    // ---- 扫描 JSON:内容、转义、空列表、缓冲边界 ----
    char js[512];
    companion_ap_t two[2] = {
        { "My\"Wi\\Fi", -50, 1 }, // 引号+反斜杠须转义
        { "中文Wi-Fi", -60, 0 },  // UTF-8 透传
    };
    int n = companion_provision_scan_json(js, sizeof(js), two, 2);
    assert(n > 0);
    assert(strcmp(js,
                  "{\"aps\":[{\"ssid\":\"My\\\"Wi\\\\Fi\",\"rssi\":-50,\"auth\":1},"
                  "{\"ssid\":\"\xE4\xB8\xAD\xE6\x96\x87Wi-Fi\",\"rssi\":-60,\"auth\":0}]}") == 0);

    n = companion_provision_scan_json(js, sizeof(js), NULL, 0);
    assert(n > 0 && strcmp(js, "{\"aps\":[]}") == 0);

    // 缓冲不足:-1,且不越界
    char tiny[24];
    assert(companion_provision_scan_json(tiny, sizeof(tiny), two, 2) == -1);
    assert(companion_provision_scan_json(tiny, sizeof(tiny), NULL, 0) > 0); // 空列表能放下

    // ---- companion_proto_get_string(POST JSON 解析所依赖)----
    char out[32];
    const char *post = "{\"ssid\":\"MyHome\",\"psk\":\"\\u4f60\\u597d\",\"name\":\"x\"}";
    assert(companion_proto_get_string(post, strlen(post), "ssid", out, sizeof(out)));
    assert(strcmp(out, "MyHome") == 0);
    assert(companion_proto_get_string(post, strlen(post), "psk", out, sizeof(out)));
    assert(strcmp(out, "\xE4\xBD\xA0\xE5\xA5\xBD") == 0); // \uXXXX 解码
    assert(!companion_proto_get_string(post, strlen(post), "missing", out, sizeof(out)));
    assert(!companion_proto_get_string("{\"ssid\":123}", 12, "ssid", out, sizeof(out))); // 非字符串
    assert(!companion_proto_get_string("{\"ssid\":", 8, "ssid", out, sizeof(out)));      // 坏消息

    printf("test_companion_provision: OK\n");
    return 0;
}
