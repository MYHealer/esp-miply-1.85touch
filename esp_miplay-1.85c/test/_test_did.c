#include <stdio.h>
#include <string.h>
#include <stdbool.h>

static char s_lamp_did[32] = {0};

static bool json_lookahead_did(const char *json)
{
    const char *p = json;
    while ((p = strstr(p, "model\":")) != NULL) {
        const char *mv = p + 7;
        while (*mv && *mv != '"') mv++;
        if (*mv == '"') mv++;
        const char *me = mv;
        while (*me && *me != '"') me++;
        int mlen = (int)(me - mv);
        bool is_light = false;
        if (mlen > 0 && mlen < 24) {
            char mm[24] = {0};
            memcpy(mm, mv, (size_t)mlen); mm[mlen] = 0;
            if (strstr(mm, ".light.") || strstr(mm, ".light") ||
                strstr(mm, "light.") || strstr(mm, "LIGHT") ||
                strstr(mm, "lamp") || strstr(mm, "Lamp")) is_light = true;
        }
        if (is_light) {
            const char *scan_start = p - 256;
            if (scan_start < json) scan_start = json;
            const char *q = scan_start;
            const char *did_pos = NULL;
            while ((q = strstr(q, "\"did\":\"")) != NULL && q < p) { did_pos = q; q += 6; }
            if (did_pos) {
                const char *dv = did_pos + 7;
                const char *de = dv;
                while (*de && *de != '"') de++;
                int dlen = (int)(de - dv);
                if (dlen > 0 && dlen < 31) {
                    memcpy(s_lamp_did, dv, (size_t)dlen); s_lamp_did[dlen] = 0;
                    printf("  → 找到台灯 did=%s (model=%.*s)\n", s_lamp_did, mlen, mv);
                    return true;
                }
            }
        }
        p = mv;
    }
    return false;
}

int main(void) {
    /* 模拟 device_list_page 大响应里台灯那个设备对象片段（含 before/after 噪声） */
    const char *resp =
      "{\"code\":0,\"result\":{\"list\":["
      "{\"did\":\"313344343\",\"uid\":2287884510,\"name\":\"台灯\",\"model\":\"yeelink.light.lamp4\",\"isOnline\":true},"
      "{\"did\":\"863857253\",\"model\":\"xiaomi.router.rd15\"},"
      "{\"did\":\"1044579191\",\"model\":\"zimi.mosq.v2\"}"
      "]}}";
    printf("测试台灯解析...\n");
    bool ok = json_lookahead_did(resp);
    printf("%s  did=%s\n", ok ? "PASS" : "FAIL", s_lamp_did);
    if (!ok || strcmp(s_lamp_did, "313344343")!=0) return 1;
    return 0;
}
