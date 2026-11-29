// 小爱登录凭据 NVS 存储实现（C，供 xiaomi_login_qr.cpp 链接）。
// ★ NVS 写入必须在内部 RAM 栈任务（UI 定时器）调用，PSRAM 栈会断言崩溃 —— 沿用原项目教训。
#include "xiaomi_login_store.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <string.h>

static const char *TAG = "xiaomi_login_store";
static const char *NS = "xiaoai_login";

static bool store_save(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(%s) failed: %s", NS, esp_err_to_name(err));
        return false;
    }
    err = nvs_set_str(h, key, value ? value : "");
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save %s failed: %s", key, esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "saved %s (%d bytes)", key, (int)strlen(value ? value : ""));
    return true;
}

static bool store_load(const char *key, char *buf, size_t buf_size)
{
    if (!buf || buf_size == 0) return false;
    buf[0] = '\0';
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(%s) failed: %s", NS, esp_err_to_name(err));
        return false;
    }
    size_t len = buf_size;
    err = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "load %s failed: %s", key, esp_err_to_name(err));
        return false;
    }
    buf[buf_size - 1] = '\0';
    return buf[0] != '\0';
}

bool xiaomi_note_save_service_token(const char *value) { return store_save("svc_token", value); }
bool xiaomi_note_save_ssecurity(const char *value)      { return store_save("ssecurity", value); }
bool xiaomi_note_save_cuser_id(const char *value)       { return store_save("cuid", value); }
bool xiaomi_note_save_pass_token(const char *value)     { return store_save("pass_token", value); }
bool xiaomi_note_save_user_id(const char *value)        { return store_save("user_id", value); }

bool xiaomi_note_load_service_token(char *buf, size_t buf_size) { return store_load("svc_token", buf, buf_size); }
bool xiaomi_note_load_ssecurity(char *buf, size_t buf_size)     { return store_load("ssecurity", buf, buf_size); }
bool xiaomi_note_load_cuser_id(char *buf, size_t buf_size)      { return store_load("cuid", buf, buf_size); }
bool xiaomi_note_load_pass_token(char *buf, size_t buf_size)    { return store_load("pass_token", buf, buf_size); }
bool xiaomi_note_load_user_id(char *buf, size_t buf_size)       { return store_load("user_id", buf, buf_size); }

bool xiaomi_note_save_oauth2_token(const char *value)            { return store_save("oauth2_st", value); }
bool xiaomi_note_load_oauth2_token(char *buf, size_t buf_size)  { return store_load("oauth2_st", buf, buf_size); }
bool xiaomi_note_save_mijia_token(const char *value)            { return store_save("mijia_st", value); }
bool xiaomi_note_load_mijia_token(char *buf, size_t buf_size)   { return store_load("mijia_st", buf, buf_size); }
bool xiaomi_note_save_mijia_ssecurity(const char *value)        { return store_save("mijia_ssec", value); }
bool xiaomi_note_load_mijia_ssecurity(char *buf, size_t buf_size) { return store_load("mijia_ssec", buf, buf_size); }

bool xiaomi_login_save_aivs_token(const char *access, const char *refresh, const char *mac_key)
{
    return store_save("aivs_access", access) &&
           store_save("aivs_refresh", refresh) &&
           store_save("aivs_mackey", mac_key);
}

bool xiaomi_login_load_aivs_token(char *access, size_t access_size,
                                  char *refresh, size_t refresh_size,
                                  char *mac_key, size_t mac_size)
{
    bool ok = store_load("aivs_access", access, access_size);
    store_load("aivs_refresh", refresh, refresh_size);
    store_load("aivs_mackey", mac_key, mac_size);
    return ok;
}

void xiaomi_login_set_aivs_step(const char *step)
{
    store_save("aivs_step", step ? step : "");
}
