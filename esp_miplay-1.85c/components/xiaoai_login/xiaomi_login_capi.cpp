// xiaomi_login_capi.cpp — 把 C++ 的 xiaomi_login_qr API 包成 C 链接，供 lvgl_port_ui.c(C) 调用。
// C++ enum class 不跨 C 边界：状态以 int 返回。
#include "xiaomi_login_qr.h"

extern "C" {

bool xiaomi_login_qr_start_capi(void)
{
    return xiaomi_login_qr_start();
}

void xiaomi_login_qr_stop_capi(void)
{
    xiaomi_login_qr_stop();
}

int xiaomi_login_qr_status_capi(void)
{
    return static_cast<int>(xiaomi_login_qr_status());
}

const char *xiaomi_login_qr_url_capi(void)
{
    return xiaomi_login_qr_url();
}

const char *xiaomi_login_qr_error_capi(void)
{
    return xiaomi_login_qr_error();
}

void xiaomi_login_qr_save_credentials_capi(void)
{
    xiaomi_login_qr_save_credentials();
}

}  // extern "C"
