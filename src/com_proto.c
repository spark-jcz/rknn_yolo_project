/*
 * com_proto.c -- 串口协议 v1.2 编解码实现（纯 C，无系统依赖）
 *
 * 帧长由 COM_FRAME_LEN 单点决定：begin() 按它清零并写 len，finish() 按它定位
 * 校验字节，com_check()/com_rx_pop() 按它切帧。所以 v1.1 -> v1.2 只改常量，
 * 心跳与图像的字节布局（偏移 11 起）完全不变，只是各自后面多了补 0。
 */
#include "com_proto.h"

#include <stdio.h>
#include <string.h>

/* ---------- 小工具：小端写入 ---------- */

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void put_i16(uint8_t *p, int16_t v)
{
    put_u16(p, (uint16_t)v);
}

static void put_f32(uint8_t *p, float v)
{
    union {
        float    f;
        uint32_t u;
    } c;
    c.f = v;
    put_u32(p, c.u);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int16_t get_i16(const uint8_t *p)
{
    return (int16_t)get_u16(p);
}

static float get_f32(const uint8_t *p)
{
    union {
        float    f;
        uint32_t u;
    } c;
    c.u = get_u32(p);
    return c.f;
}

/* ---------- 公共头 / 校验 ---------- */

static void begin(uint8_t *f, uint32_t ts_ms, uint8_t type)
{
    memset(f, 0, COM_FRAME_LEN);
    f[0] = COM_HDR0;
    f[1] = COM_HDR1;
    put_u16(&f[2], (uint16_t)COM_FRAME_LEN);
    put_u32(&f[4], ts_ms);
    f[8]  = COM_ID_SENDER;
    f[9]  = COM_ID_RECEIVER;
    f[10] = type;
}

static void finish(uint8_t *f)
{
    uint8_t sum = 0;
    int i;
    for (i = 0; i < COM_FRAME_LEN - 1; i++) {
        sum = (uint8_t)(sum + f[i]);
    }
    f[COM_FRAME_LEN - 1] = (uint8_t)((uint8_t)(~sum) + 1u);
}

/* ---------- 打包 ---------- */

void com_pack_heartbeat(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms,
                        uint8_t status, uint16_t seq)
{
    begin(f, ts_ms, COM_T_HEARTBEAT);
    f[11] = status;
    f[12] = COM_MODE_UNKNOWN;
    put_u16(&f[13], seq);
    finish(f);
}

void com_pack_waypoints(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms,
                        uint16_t speed_cms, const com_vec3f *wp, int n)
{
    int i;
    if (n < 0) {
        n = 0;
    } else if (n > COM_WP_MAX) {
        n = COM_WP_MAX;
    }
    begin(f, ts_ms, COM_T_WAYPOINT);
    put_u16(&f[COM_WP_OFF_SPEED], speed_cms);
    f[COM_WP_OFF_COUNT] = (uint8_t)n;
    for (i = 0; i < n; i++) {
        uint8_t *p = &f[COM_WP_OFF_POINTS + i * COM_WP_BYTES];
        put_f32(p + 0, wp[i].x);
        put_f32(p + 4, wp[i].y);
        put_f32(p + 8, wp[i].z);
    }
    finish(f);
}

void com_pack_image(uint8_t f[COM_FRAME_LEN], uint32_t ts_ms, uint8_t valid,
                    uint8_t confidence, const com_box *box)
{
    begin(f, ts_ms, COM_T_IMAGE);

    if (!valid || box == NULL) {
        /* 无目标帧：valid=0，其余全 0 */
        f[11] = 0;
        f[12] = 0;
        finish(f);
        return;
    }

    f[11] = 1;
    f[12] = (confidence > 100u) ? 100u : confidence;
    put_i16(&f[13], box->tl.x);
    put_i16(&f[15], box->tl.y);
    put_i16(&f[17], box->tr.x);
    put_i16(&f[19], box->tr.y);
    put_i16(&f[21], box->br.x);
    put_i16(&f[23], box->br.y);
    put_i16(&f[25], box->bl.x);
    put_i16(&f[27], box->bl.y);
    finish(f);
}

/* ---------- 校验 ---------- */

com_err com_check(const uint8_t f[COM_FRAME_LEN])
{
    uint16_t len;
    uint8_t  sum = 0;
    int i;

    if (f[0] != COM_HDR0 || f[1] != COM_HDR1) {
        return COM_E_HEADER;
    }
    len = get_u16(&f[2]);
    if (len != (uint16_t)COM_FRAME_LEN) {
        return COM_E_LEN;
    }
    for (i = 0; i < COM_FRAME_LEN; i++) {
        sum = (uint8_t)(sum + f[i]);
    }
    if (sum != 0) {
        return COM_E_CHECKSUM;
    }
    if (f[10] < COM_T_HEARTBEAT || f[10] > COM_T_IMAGE) {
        return COM_E_TYPE;
    }
    return COM_OK;
}

const char *com_err_str(com_err e)
{
    switch (e) {
    case COM_OK:          return "OK";
    case COM_E_HEADER:    return "帧头错误";
    case COM_E_LEN:       return "长度错误(len!=208)";
    case COM_E_CHECKSUM:  return "校验失败";
    case COM_E_TYPE:      return "帧类型非法";
    default:              return "未知错误";
    }
}

/* ---------- 解析 ---------- */

int com_parse_heartbeat(const uint8_t f[COM_FRAME_LEN], com_heartbeat *out)
{
    if (com_check(f) != COM_OK || f[10] != COM_T_HEARTBEAT) {
        return -1;
    }
    out->ts_ms  = get_u32(&f[4]);
    out->status = f[11];
    out->mode   = f[12];
    out->seq    = get_u16(&f[13]);
    return 0;
}

int com_parse_waypoints(const uint8_t f[COM_FRAME_LEN], com_waypoints *out)
{
    int i;
    int n;
    if (com_check(f) != COM_OK || f[10] != COM_T_WAYPOINT) {
        return -1;
    }
    n = f[COM_WP_OFF_COUNT];
    /* n == 0 不是「空航迹」而是非法：空任务应由上层拒绝，不该占用协议字段 */
    if (n < 1 || n > COM_WP_MAX) {
        return -1;
    }
    out->ts_ms     = get_u32(&f[4]);
    out->speed_cms = get_u16(&f[COM_WP_OFF_SPEED]);
    out->n         = n;
    for (i = 0; i < n; i++) {
        const uint8_t *p = &f[COM_WP_OFF_POINTS + i * COM_WP_BYTES];
        out->wp[i].x = get_f32(p + 0);
        out->wp[i].y = get_f32(p + 4);
        out->wp[i].z = get_f32(p + 8);
    }
    return 0;
}

int com_parse_image(const uint8_t f[COM_FRAME_LEN], com_image *out)
{
    if (com_check(f) != COM_OK || f[10] != COM_T_IMAGE) {
        return -1;
    }
    out->ts_ms      = get_u32(&f[4]);
    out->valid      = f[11];
    out->confidence = f[12];
    out->box.tl.x   = get_i16(&f[13]);
    out->box.tl.y   = get_i16(&f[15]);
    out->box.tr.x   = get_i16(&f[17]);
    out->box.tr.y   = get_i16(&f[19]);
    out->box.br.x   = get_i16(&f[21]);
    out->box.br.y   = get_i16(&f[23]);
    out->box.bl.x   = get_i16(&f[25]);
    out->box.bl.y   = get_i16(&f[27]);
    return 0;
}

/* ---------- 流式接收 ---------- */

void com_rx_init(com_rx *rx)
{
    rx->len          = 0;
    rx->resync_bytes = 0;
    rx->bad_frames   = 0;
}

int com_rx_push(com_rx *rx, const uint8_t *data, size_t n)
{
    if (n >= COM_RX_CAP) {
        /* 一次灌入超过整个缓冲：只保留最后 COM_RX_CAP 字节 */
        rx->resync_bytes += (uint32_t)(rx->len + n - COM_RX_CAP);
        data += (n - COM_RX_CAP);
        n = COM_RX_CAP;
        rx->len = 0;
    } else if (rx->len + n > COM_RX_CAP) {
        size_t drop = rx->len + n - COM_RX_CAP;
        memmove(rx->buf, rx->buf + drop, rx->len - drop);
        rx->len -= drop;
        rx->resync_bytes += (uint32_t)drop;
    }
    memcpy(rx->buf + rx->len, data, n);
    rx->len += n;
    return 0;
}

int com_rx_pop(com_rx *rx, uint8_t out[COM_FRAME_LEN])
{
    while (rx->len >= 2) {
        size_t i = 0;

        /* 找帧头 */
        while (i + 1 < rx->len &&
               !(rx->buf[i] == COM_HDR0 && rx->buf[i + 1] == COM_HDR1)) {
            i++;
        }
        if (i > 0) {
            memmove(rx->buf, rx->buf + i, rx->len - i);
            rx->resync_bytes += (uint32_t)i;
            rx->len -= i;
        }
        if (rx->len < (size_t)COM_FRAME_LEN) {
            return 0;   /* 等更多数据 */
        }
        if (com_check(rx->buf) == COM_OK) {
            memcpy(out, rx->buf, COM_FRAME_LEN);
            rx->len -= COM_FRAME_LEN;
            memmove(rx->buf, rx->buf + COM_FRAME_LEN, rx->len);
            return 1;
        }
        /* 候选帧非法：丢 1 字节重新找头（可能是伪 A5 DA） */
        rx->bad_frames++;
        rx->len--;
        memmove(rx->buf, rx->buf + 1, rx->len);
    }
    return 0;
}

/* ---------- 调试 ---------- */

void com_hexdump(const char *tag, const uint8_t *p, size_t n)
{
    size_t i;
    if (tag) {
        printf("%s", tag);
    }
    for (i = 0; i < n; i++) {
        printf("%02X", p[i]);
        if (i + 1 < n) {
            printf(" ");
        }
    }
    printf("\n");
}
