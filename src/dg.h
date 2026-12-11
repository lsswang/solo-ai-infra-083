/*
 * dg.h — 危化报关单流式处理的公共定义
 *
 * 本头文件只放定长标量、定长数组与纯函数：任何模块都不得据此在堆上
 * 按单据数量线性分配结构，保证内存高点与累计报关单数无关。
 */
#ifndef DG_H
#define DG_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- 恒定资源上限：与累计单据数量无关 ---------- */
#define DG_STACK_CAP   16   /* 标签栈定深，报文模式深度为 4 */
#define DG_STAGE_CAP   4096 /* 路径A：单单在途品项紧凑缓冲硬上限 */
#define DG_RING_CAP    2048 /* 重播去重环槽位，定长覆盖 */
#define DG_NAME_CAP    96
#define DG_CODE_CAP    24
#define DG_ID_CAP      40
#define DG_ATTR_CAP    512
#define DG_TEXT_CAP    1024
#define DG_ENT_CAP     64
#define DG_TAGNAME_CAP 40

/* 标签词法 ID */
enum {
    TAG_UNK = 0, TAG_DECL, TAG_ITEMS, TAG_ITEM, TAG_NAME, TAG_CLASS,
    TAG_NET, TAG_GROSS, TAG_TAIL, TAG_CANCEL
};

/* 整单作废原因 */
typedef enum {
    DG_OK = 0,
    DG_ERR_TRUNC,        /* 半途截断 / EOF 未闭合 */
    DG_ERR_MISMATCH,     /* 标签错配 */
    DG_ERR_TAIL,         /* 尾签件数/毛重/摘要核账失配 */
    DG_ERR_NO_TAIL,      /* 闭合根标签前未见合格尾签 */
    DG_ERR_CANCELED,     /* 中途作废标记 */
    DG_ERR_ENTITY,       /* 非法字符实体 */
    DG_ERR_STACK,        /* 标签越出恒定栈深 */
    DG_ERR_STAGE_CAP,    /* 路径A单单缓冲触顶 */
    DG_ERR_OVERFLOW,     /* 定长字段缓冲触顶 */
    DG_ERR_BAD_NUM       /* 数字字段无法解析 */
} dg_status_t;

/* 单条品项的紧凑定长记录 */
typedef struct {
    uint32_t seq;
    char     code[DG_CODE_CAP];
    char     name[DG_NAME_CAP];
    uint8_t  klass;
    uint64_t net_milli;
    uint64_t gross_milli;
} dg_item_t;

/* 尾签闭环后一次性对外吐出的整单摘要 */
typedef struct {
    char     id[DG_ID_CAP];
    char     berth[16];
    char     yard[16];
    char     check[32];
    uint32_t n_items;
    uint64_t gross_milli;
    uint64_t net_milli;
    uint8_t  max_class;
    uint64_t digest;
    /* 路径A时指向解析器内定长暂存区，仅回调期间有效；路径B为 NULL */
    const dg_item_t* items;
    char     spool_final[340];
} dg_commit_t;

/* ---------- FNV-1a 64：流式增量摘要，状态仅一个 uint64 ---------- */
static inline uint64_t fnv1a_buf(const void* p, size_t n, uint64_t h) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}
#define FNV1A_INIT 0xcbf29ce484222325ULL

/* 品项规范化行：生成器、流式解析、参考解析三方必须逐字节同构 */
static inline uint64_t dg_canon_item(uint64_t h, const dg_item_t* it) {
    char line[DG_NAME_CAP + 160];
    int n = snprintf(line, sizeof(line),
                     "%u|%s|%s|%u|%llu|%llu\n",
                     it->seq, it->code, it->name, (unsigned)it->klass,
                     (unsigned long long)it->net_milli,
                     (unsigned long long)it->gross_milli);
    if (n <= 0) return h;
    return fnv1a_buf(line, (size_t)n, h);
}

/* 十进制定点数（千克，毫秒位三位）解析，允许缺位小数 */
static inline int dg_parse_milli(const char* s, size_t n, uint64_t* out) {
    uint64_t whole = 0, frac = 0;
    size_t i = 0, frac_digits = 0;
    int dot = 0;
    while (i < n && s[i] == ' ') i++;
    if (i == n) return -1;
    for (; i < n; i++) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            if (!dot) {
                whole = whole * 10 + (uint64_t)(c - '0');
            } else if (frac_digits < 3) {
                frac = frac * 10 + (uint64_t)(c - '0');
                frac_digits++;
            } /* 超出三位的尾码丢弃，生成器恒为三位 */
        } else if (c == '.' && !dot) {
            dot = 1;
        } else if (c == ' ') {
            break;
        } else {
            return -1;
        }
    }
    while (frac_digits < 3) { frac *= 10; frac_digits++; }
    *out = whole * 1000ULL + frac;
    return 0;
}

/* 尾签十六进制摘要解析 */
static inline int dg_parse_hex64(const char* s, size_t n, uint64_t* out) {
    uint64_t v = 0;
    size_t used = 0;
    if (n >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; n -= 2; }
    if (n == 0 || n > 16) return -1;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return -1;
        v = (v << 4) | d;
        used++;
    }
    if (used == 0) return -1;
    *out = v;
    return 0;
}

/* 码点编码为 UTF-8 写入定长缓冲 */
static inline int dg_utf8_put(uint32_t cp, uint8_t* out, size_t cap, int* n) {
    int len;
    if (cp <= 0x7F) len = 1;
    else if (cp <= 0x7FF) len = 2;
    else if (cp <= 0xFFFF) len = 3;
    else if (cp <= 0x10FFFF) len = 4;
    else return -1;
    if ((size_t)(*n) + (size_t)len > cap) return -1;
    switch (len) {
    case 1: out[(*n)++] = (uint8_t)cp; break;
    case 2:
        out[(*n)++] = (uint8_t)(0xC0 | (cp >> 6));
        out[(*n)++] = (uint8_t)(0x80 | (cp & 0x3F));
        break;
    case 3:
        out[(*n)++] = (uint8_t)(0xE0 | (cp >> 12));
        out[(*n)++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[(*n)++] = (uint8_t)(0x80 | (cp & 0x3F));
        break;
    default:
        out[(*n)++] = (uint8_t)(0xF0 | (cp >> 18));
        out[(*n)++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
        out[(*n)++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[(*n)++] = (uint8_t)(0x80 | (cp & 0x3F));
        break;
    }
    return 0;
}

/*
 * 字符实体解码：数字实体（十进制/十六进制）与命名字体。
 * 输出为解码后的 UTF-8 字节，可含多码点（如 &chem; => 化学）。
 * name 不含起始 '&' 与收尾 ';'。
 */
static inline int dg_entity_decode(const uint8_t* name, int n,
                                   uint8_t* out, size_t cap, int* out_n) {
    *out_n = 0;
    if (n <= 0) return -1;
    if (name[0] == '#') {
        uint32_t cp = 0;
        int i = 1, hex = 0;
        if (n >= 2 && (name[1] == 'x' || name[1] == 'X')) { hex = 1; i = 2; }
        if (i >= n) return -1;
        for (; i < n; i++) {
            uint8_t c = name[i];
            uint32_t d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (hex && c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
            else if (hex && c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
            else return -1;
            cp = cp * (hex ? 16u : 10u) + d;
            if (cp > 0x10FFFF) return -1;
        }
        if (cp >= 0xD800 && cp <= 0xDFFF) return -1;
        return dg_utf8_put(cp, out, cap, out_n);
    }
    struct { const char* n; const uint8_t* b; int len; } tab[] = {
        { "amp",    (const uint8_t*)"&",      1 },
        { "lt",     (const uint8_t*)"<",      1 },
        { "gt",     (const uint8_t*)">",      1 },
        { "quot",   (const uint8_t*)"\"",     1 },
        { "apos",   (const uint8_t*)"'",      1 },
        { "fire",   (const uint8_t*)"\xE7\x81\xAB", 3 },             /* 火 */
        { "danger", (const uint8_t*)"\xE5\x8D\xB1", 3 },             /* 危 */
        { "chem",   (const uint8_t*)"\xE5\x8C\x96\xE5\xAD\xA6", 6 }  /* 化学 */
    };
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        if ((int)strlen(tab[i].n) == n) {
            int ok = 1;
            for (int j = 0; j < n; j++)
                if (name[j] != (uint8_t)tab[i].n[j]) { ok = 0; break; }
            if (ok) {
                if ((size_t)tab[i].len > cap) return -1;
                for (int j = 0; j < tab[i].len; j++) out[j] = tab[i].b[j];
                *out_n = tab[i].len;
                return 0;
            }
        }
    }
    return -1;
}

/* ---------- 通用动态字节缓冲，仅用于生成器与测试拼装 ---------- */
typedef struct {
    uint8_t* p;
    size_t   n;
    size_t   cap;
} dg_buf;

static inline int dg_buf_put(dg_buf* b, const void* p, size_t n) {
    if (b->n + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        while (nc < b->n + n) nc *= 2;
        uint8_t* np = (uint8_t*)realloc(b->p, nc);
        if (!np) return -1;
        b->p = np;
        b->cap = nc;
    }
    for (size_t i = 0; i < n; i++) b->p[b->n + i] = ((const uint8_t*)p)[i];
    b->n += n;
    return 0;
}
static inline int dg_buf_puts(dg_buf* b, const char* s) {
    return dg_buf_put(b, s, strlen(s));
}
static inline int dg_buf_putf(dg_buf* b, const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n >= sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    return dg_buf_put(b, tmp, (size_t)n);
}
static inline void dg_buf_free(dg_buf* b) {
    free(b->p);
    b->p = NULL; b->n = b->cap = 0;
}

#endif /* DG_H */
