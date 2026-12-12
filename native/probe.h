#ifndef PROBE_PLUGIN_H
#define PROBE_PLUGIN_H

#include <stdint.h>

/*
 * 测力探头插件 ABI。A、B 两套插件导出完全相同的符号名，
 * 各自在 .so 内部以 static 变量保存本路零点。
 */
#ifdef __cplusplus
extern "C" {
#endif

/* 去皮：把当前原码记录为本路零点 */
void probe_tare(int32_t raw_code);

/* 原码换算：(原码 - 零点) * 本库倍率 */
int32_t probe_convert(int32_t raw_code);

#ifdef __cplusplus
}
#endif

#endif /* PROBE_PLUGIN_H */
