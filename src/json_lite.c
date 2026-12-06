/*
 * json_lite.c -- 航迹 JSON 极简提取器
 */
#include "json_lite.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t errlen, const char *msg)
{
    if (err && errlen) {
        snprintf(err, errlen, "%s", msg);
    }
}

static const char *skip_ws(const char *p)
{
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

/*
 * 在 [s, s+n) 范围内查找 "key" : value 中的 value 起始位置。
 * 只匹配"字符串后紧跟冒号"的情形，忽略普通字符串值。
 */
static const char *find_value_n(const char *s, size_t n, const char *key)
{
    size_t klen = strlen(key);
    const char *p = s;
    const char *end = s + n;

    while (p < end) {
        const char *q;
        const char *e;
        int esc = 0;

        while (p < end && *p != '"') {
            p++;
        }
        if (p >= end) {
            return NULL;
        }
        q = p + 1;
        e = q;
        while (e < end) {
            if (!esc && *e == '"') {
                break;
            }
            esc = (!esc && *e == '\\') ? 1 : 0;
            e++;
        }
        if (e >= end) {
            return NULL;
        }
        if ((size_t)(e - q) == klen && strncmp(q, key, klen) == 0) {
            const char *r = e + 1;
            while (r < end && isspace((unsigned char)*r)) {
                r++;
            }
            if (r < end && *r == ':') {
                r++;
                while (r < end && isspace((unsigned char)*r)) {
                    r++;
                }
                return r;
            }
        }
        p = e + 1;
    }
    return NULL;
}

static const char *find_value(const char *s, const char *key)
{
    return find_value_n(s, strlen(s), key);
}

static int read_double(const char **pp, double *out)
{
    const char *p = *pp;
    char *end = NULL;
    double v;

    errno = 0;
    v = strtod(p, &end);
    if (end == p) {
        return -1;
    }
    *pp = end;
    *out = v;
    return 0;
}

/* p 指向 '[' 或 '{'；成功返回后 p 指向该元素之后 */
static int parse_point(const char **pp, double xyz[3])
{
    const char *p = skip_ws(*pp);

    if (*p == '[') {
        int i;
        p++;
        for (i = 0; i < 3; i++) {
            p = skip_ws(p);
            if (read_double(&p, &xyz[i]) != 0) {
                return -1;
            }
            p = skip_ws(p);
            if (i < 2) {
                if (*p != ',') {
                    return -1;
                }
                p++;
            }
        }
        p = skip_ws(p);
        if (*p != ']') {
            return -1;
        }
        *pp = p + 1;
        return 0;
    }

    if (*p == '{') {
        const char *start = p;
        const char *end = strchr(p, '}');
        static const char *keys[3] = { "x", "y", "z" };
        int i;

        if (!end) {
            return -1;
        }
        for (i = 0; i < 3; i++) {
            const char *v = find_value_n(start, (size_t)(end - start), keys[i]);
            if (!v || read_double(&v, &xyz[i]) != 0) {
                return -1;
            }
        }
        *pp = end + 1;
        return 0;
    }

    return -1;
}

int jl_parse_waypoints(const char *text, jl_waypoints *out, char *err, size_t errlen)
{
    const char *v;

    if (!text) {
        set_err(err, errlen, "文本为空");
        return -1;
    }
    memset(out, 0, sizeof(*out));

    /* speed 可选 */
    v = find_value(text, "speed");
    if (v) {
        double d;
        const char *q = v;
        if (read_double(&q, &d) == 0) {
            out->speed     = d;
            out->has_speed = 1;
        }
    }

    v = find_value(text, "waypoints");
    if (!v) {
        set_err(err, errlen, "缺少 waypoints 字段");
        return -1;
    }
    if (*v != '[') {
        set_err(err, errlen, "waypoints 不是数组");
        return -1;
    }
    v++;

    for (;;) {
        double xyz[3];

        v = skip_ws(v);
        if (*v == ']') {
            break;
        }
        if (*v == '\0') {
            set_err(err, errlen, "waypoints 数组未闭合");
            return -1;
        }
        if (out->n_wp >= JL_MAX_WP) {
            /* 不能静默截断：多出的点会让飞控执行一条比指令更短的航线，
             * 且现场完全没有提示。报错交给上层整份拒绝并落日志。 */
            set_err(err, errlen, "航迹点数超过上限");
            return -1;
        }
        if (parse_point(&v, xyz) != 0) {
            set_err(err, errlen, "航迹点格式错误");
            return -1;
        }
        out->wp[out->n_wp][0] = xyz[0];
        out->wp[out->n_wp][1] = xyz[1];
        out->wp[out->n_wp][2] = xyz[2];
        out->n_wp++;

        v = skip_ws(v);
        if (*v == ',') {
            v++;
            continue;
        }
        if (*v == ']') {
            break;
        }
        set_err(err, errlen, "waypoints 元素分隔符错误");
        return -1;
    }

    if (out->n_wp == 0) {
        set_err(err, errlen, "waypoints 为空");
        return -1;
    }
    return 0;
}
