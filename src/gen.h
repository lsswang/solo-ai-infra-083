/*
 * gen.h — 确定性危化报关单流生成器
 *
 * 同一种子下输出逐字节可复现；摘要由规范化品项行的 FNV-1a 增量算出，
 * 与解析端 dg_canon_item 完全同构，保证“生成即真值”。
 */
#ifndef GEN_H
#define GEN_H

#include "dg.h"

typedef struct { uint64_t s; } dg_rng;
static inline uint64_t dg_rng_next(dg_rng* r) {
    uint64_t x = r->s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    r->s = x;
    return x;
}
void dg_rng_seed(dg_rng* r, uint64_t seed);

/* 构造一份完整单据（含正确尾签），可按需施加作废/篡改 */
typedef enum {
    MUT_NONE = 0,
    MUT_TAIL_COUNT,   /* 尾签件数造假 */
    MUT_TAIL_GROSS,   /* 尾签毛重造假 */
    MUT_TAIL_DIGEST,  /* 尾签摘要造假（仍为合法十六进制） */
    MUT_TRUNCATE,     /* 半途截断：只写前半股 */
    MUT_MISMATCH,     /* 标签错配：</gross> 误写为 </net> */
    MUT_CANCEL,       /* 中途作废标记 */
    MUT_BAD_ENTITY    /* 非法字符实体 */
} dg_mut_t;

void dg_gen_doc(dg_buf* out, const dg_rng* rng, uint64_t doc_idx,
                uint32_t n_items, dg_mut_t mut);

/* 测试钩子：返回生成端真值摘要（与 dg_gen_doc 同 rng 同内容） */
typedef struct {
    uint64_t digest;
    uint64_t sum_gross;
    uint64_t sum_net;
    uint32_t n_items;
    uint8_t  max_class;
    dg_item_t items[DG_STAGE_CAP];
} dg_gen_truth;
void dg_gen_truth_of(const dg_rng* rng, uint64_t doc_idx,
                     uint32_t n_items, dg_gen_truth* t);

/* 性能台：1500 份 / 4.5 万条，按比例夹带篡改与跨块实体 */
void dg_gen_bench_stream(dg_buf* out, uint64_t seed, uint32_t docs,
                         uint32_t items_each);

#endif
