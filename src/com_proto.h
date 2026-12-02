/*
 * com_proto.h -- 视觉端 -> 飞控 串口协议 v1.1（74 字节定长帧）
 *
 * 规格文档：../rknn_yolo_project/comProtocol.md
 *
 * 本文件不含任何 Linux 系统调用或第三方依赖，可原样移植进
 * rknn_yolo_project 的工程里（只需把 .c 加进 CMakeLists）。
 *
 * 帧结构：
 *   0-1   A5 DA
 *   2-3   len = 74 (0x004A) 小端
 *   4-7   timestamp_ms      小端，程序启动从 0 起，每 ms +1
 *   8     sender_id  = 0x10
 *   9     receiver_id= 0x20
 *   10    frame_type 0x01 心跳 / 0x02 航迹 / 0x03 图像
 *   11-72 payload 62 字节
 *   73    checksum = 前 73 字节累加取反加一
 */
#ifndef COM_PROTO_H
#define COM_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 常量 ---- */
#define COM_FRAME_LEN       74
#define COM_PAYLOAD_LEN     62
#define COM_HDR0            0xA5u
#define COM_HDR1            0xDAu
#define COM_ID_SENDER       0x10u   /* 视觉端 */
#define COM_ID_RECEIVER     0x20u   /* 飞控 */
#define COM_MODE_UNKNOWN    0xFFu   /* 视觉端不可知飞控模式 */

#define COM_T_HEARTBEAT     0x01u
#define COM_T_WAYPOINT      0x02u
#define COM_T_IMAGE         0x03u

/* heartbeat.status 位定义 */
#define COM_ST_VISION_ALIVE     0x01u   /* bit0 视觉进程在线 */
#define COM_ST_WAYPOINT_LOADED  0x02u   /* bit1 航迹已装订 */
#define COM_ST_VIDEO_VALID      0x04u   /* bit2 视频流有效（<500ms 内有帧） */
#define COM_ST_TARGET_PRESENT   0x08u   /* bit3 当前有目标 */

#define COM_WP_COUNT        5       /* 固定 5 个航迹点 */
#define COM_HB_PERIOD_MS    200     /* 心跳周期 5Hz */
#define COM_WP_BURST        3       /* 航迹帧每轮连发次数 */

/* ---- 数据类型 ---- */
typedef struct { float x, y, z; } com_vec3f;
typedef struct { int16_t x, y; } com_pt2;

/* 四角顺序固定：TL 左上 / TR 右上 / BR 右下 / BL 左下 */
typedef struct {
    com_pt2 tl, tr, br, bl;
} com_box;

typedef enum {
    COM_OK = 0,
    COM_E_HEADER,     /* 帧头不是 A5 DA */
    COM_E_LEN,        /* len != 74 */
    COM_E_CHECKSUM,   /* 校验失败 */
    COM_E_TYPE        /* frame_type 非法 */
} com_err;

typedef struct {
    uint32_t ts_ms;
    uint8_t  status;
    uint8_t  mode;
    uint16_t seq;
} com_heartbeat;

typedef struct {
    uint32_t ts_ms;
    uint16_t speed_cms;
    com_vec3f wp[COM_WP_COUNT];
} com_waypoints;

typedef struct {
    uint32_t ts_ms;
    uint8_t  valid;
    uint8_t  confidence;   /* 0-100 */
    com_box  box;          /* 画面中心为原点，x 右正，y 下正，像素 */
} com_image;

/* ---- 打包 ---- */
void com_pack_heartbeat(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms,
                        uint8_t status, uint16_t seq);

void com_pack_waypoints(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms,
                        uint16_t speed_cms, const com_vec3f wp[COM_WP_COUNT]);

/*
 * valid == 0 时内部强制把四角与置信度清零，忽略传入的 box，
 * 防止调用方忘记清零（无目标帧必须全 0）。
 */
void com_pack_image(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms,
                    uint8_t valid, uint8_t confidence, const com_box *box);

/* ---- 校验与解析（输入必须是完整 74 字节帧）---- */
com_err com_check(const uint8_t f[COM_FRAME_LEN]);
const char *com_err_str(com_err e);

int com_parse_heartbeat(const uint8_t f[COM_FRAME_LEN], com_heartbeat *out);
int com_parse_waypoints(const uint8_t f[COM_FRAME_LEN], com_waypoints *out);
int com_parse_image(const uint8_t f[COM_FRAME_LEN], com_image *out);

/* ---- 流式接收：从连续字节流中恢复帧 ---- */
#define COM_RX_CAP 1024

typedef struct {
    uint8_t  buf[COM_RX_CAP];
    size_t   len;
    uint32_t resync_bytes;   /* 为重新同步被丢弃的字节数 */
    uint32_t bad_frames;     /* 校验失败的候选帧数 */
} com_rx;

void com_rx_init(com_rx *rx);
int  com_rx_push(com_rx *rx, const uint8_t *data, size_t n);  /* 0 成功 */
int  com_rx_pop(com_rx *rx, uint8_t out[COM_FRAME_LEN]);      /* 1 = 取到一帧 */

/* ---- 调试辅助 ---- */
void com_hexdump(const char *tag, const uint8_t *p, size_t n);

#ifdef __cplusplus
}
#endif


#endif /* COM_PROTO_H */
