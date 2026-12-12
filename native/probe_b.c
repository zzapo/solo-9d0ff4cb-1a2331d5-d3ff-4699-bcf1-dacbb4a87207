#include <stdint.h>

/* 探头 B 插件：换算倍率 3，零点初值 0（每轮重新 dlopen 时归零） */
static int32_t g_zero = 0;

void probe_tare(int32_t raw_code) {
    g_zero = raw_code;
}

int32_t probe_convert(int32_t raw_code) {
    return (raw_code - g_zero) * 3;
}
