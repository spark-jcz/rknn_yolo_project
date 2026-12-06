/*
 * json_lite.h -- 极简 JSON 提取器，只解析航迹文件需要的两个字段
 *
 * 不做通用 JSON 解析，只处理总控机下发的固定结构：
 *   { "speed": 2.0, "waypoints": [[x,y,z], ...] }
 * 同时兼容 waypoints 元素写成 {"x":..,"y":..,"z":..} 的形式。
 *
 * 无第三方依赖，可移植。
 */
#ifndef JSON_LITE_H
#define JSON_LITE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 与协议的单帧点数上限保持一致（COM_WP_MAX）；两者不一致会导致
 * 「总控机发了合法点数、这里却解析不下」。 */
#define JL_MAX_WP 16

typedef struct {
    int    has_speed;
    double speed;                 /* m/s */
    int    n_wp;                  /* 实际解析到的点数 */
    double wp[JL_MAX_WP][3];      /* x, y, z (m, NED, z 向下为正) */
} jl_waypoints;

/*
 * 返回值：0 成功，-1 失败（err 里是原因）
 * 解析成功后由调用方校验 1 <= n_wp <= COM_WP_MAX（协议 v1.2）。
 */
int jl_parse_waypoints(const char *text, jl_waypoints *out, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* JSON_LITE_H */
