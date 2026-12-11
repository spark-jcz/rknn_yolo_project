/*
 * com_proto.h -- 视觉端 -> 飞控 串口协议 v1.2（208 字节定长帧）
 *
 * 规格文档：../rknn_yolo_project/comProtocol.md
 *
 * 本文件不含任何 Linux 系统调用或第三方依赖，可原样移植进
 * rknn_yolo_project 的工程里（只需把 .c 加进 CMakeLists）。
 *
 * v1.2 把帧长从 74 放大到 208，三类帧统一长度，用于支持最多 16 个航迹点。
 * 接收侧因此永远是「切固定 208 字节」，不需要按 len 决定切多少。
 * v1.1 与 v1.2 的字节布局不兼容，两端必须同版本。
 *
 * 帧结构：
 *   0-1   A5 DA
 *   2-3   len = 208 (0x00D0) 小端
 *   4-7   timestamp_ms      小端，程序启动从 0 起，每 ms +1
 *   8     sender_id  = 0x10
 *   9     receiver_id= 0x20
 *   10    frame_type 0x01 心跳 / 0x02 航迹 / 0x03 图像
 *   11-206 payload 196 字节
 *   207   checksum = 前 207 字节累加取反加一（整帧和低 8 位为 0）
 *
 * payload 按类型划分（未用字节一律补 0）：
 *   0x01 心跳  11 status / 12 mode / 13-14 seq
 *   0x02 航迹  11-12 speed_cms / 13 n_pts / 14-205 16 点 × 12 / 206 保留
 *   0x03 图像  11 valid / 12 confidence / 13-28 四角 int16
 */
#ifndef COM_PROTO_H
#define COM_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 常量 ---- */
#define COM_FRAME_LEN       208     /* 三类帧统一帧长，接收侧按此定长切分 */
#define COM_PAYLOAD_LEN     196     /* 11..206 */
#define COM_HDR_LEN         11      /* 0..10 */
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

/*
 * 航迹点数：一帧最多 16 点（14 + 16×12 = 206，正好用满到保留字节前）。
 * 点数由 n_pts 显式给出，不能靠「全 0 点」判断结束 —— 原点 (0,0,0) 是合法航点，
 * 任务里一带「返航到起点」就会被误判成提前结束。
 */
#define COM_WP_MAX          16      /* 单帧最多点数 */
#define COM_WP_BYTES        12      /* 每点 3×float32 */
#define COM_WP_OFF_SPEED    11      /* speed_cms（小端 u16）在帧内的偏移 */
#define COM_WP_OFF_COUNT    13      /* n_pts（u8）在帧内的偏移 */
#define COM_WP_OFF_POINTS   14      /* 首个点 x 在帧内的偏移 */

#define COM_HB_PERIOD_MS    200     /* 心跳周期 5Hz */
/*
 * 航迹帧每次事件的发送次数：1。
 * 交付要求是「首次装订发一次、收到新航迹发一次，其余情况都不发」，
 * 因此不存在连发、补发与周期重发。曾经是 3 帧，与 10 秒重发一起用于抗丢帧；
 * 改成 1 之后飞控丢一帧就永久丢失，只能靠总控机重新下发，
 * 这是「其他情况都不发」这条要求带来的必然代价，不要再改回 3。
 */
#define COM_WP_BURST        1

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
    COM_E_LEN,        /* len != 208 */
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
    int      n;                       /* 有效点数 1..COM_WP_MAX */
    com_vec3f wp[COM_WP_MAX];         /* 只用前 n 个，其余不参与编码 */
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

/*
 * n 为有效点数，超出 0..COM_WP_MAX 会被钳到边界（调用方应先自行拒绝）。
 * 未用点补 0，但接收侧必须靠 n_pts 判断点数，不能靠补 0 判断结束。
 */
void com_pack_waypoints(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms,
                        uint16_t speed_cms, const com_vec3f *wp, int n);

/*
 * valid == 0 时内部强制把四角与置信度清零，忽略传入的 box，
 * 防止调用方忘记清零（无目标帧必须全 0）。
 */
void com_pack_image(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms,
                    uint8_t valid, uint8_t confidence, const com_box *box);

/* ---- 校验与解析（输入必须是完整 208 字节帧）---- */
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
