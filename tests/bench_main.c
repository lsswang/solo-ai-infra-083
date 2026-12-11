/*
 * bench_main.c — 性能与对齐终检
 *
 * 流量：1500 份报关单、合计 45000 条品项，按固定比例夹带跨块实体、
 * 空块与七类坏单/篡改尾签；以 1 字节与混合粒度两种方式慢喂。
 * 指标：单核墙钟 <= 1500 ms；RSS 高点 < 120 MiB；
 *       分列词法/实体解码用时与尾签核账用时；
 *       闭环单与整段参考解析逐单逐字段对齐。
 */
#include "stream.h"
#include "ref.h"
#include "gen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>

#define BENCH_DOCS   1500
#define BENCH_ITEMS  30
#define LIMIT_MS     1500.0
#define LIMIT_RSS_MB 120

typedef struct { dg_commit_t c[BENCH_DOCS + 16]; size_t n; uint64_t aborts; } bigcol;
static void bcommit(void* ud, const dg_commit_t* c) {
    bigcol* k = (bigcol*)ud;
    if (k->n < BENCH_DOCS + 16) k->c[k->n++] = *c;
}
static void babort(void* ud, dg_status_t r) { (void)r; ((bigcol*)ud)->aborts++; }

static uint64_t ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
static long rss_mb(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_maxrss / 1024; /* Linux ru_maxrss 单位 KB */
}

static int cmp_id(const void* a, const void* b) {
    return strcmp(((const dg_commit_t*)a)->id, ((const dg_commit_t*)b)->id);
}

int main(void) {
    /* 1) 造流（计时单列，不计入解析预算） */
    uint64_t t0 = ms_now();
    dg_buf stream = {0};
    dg_gen_bench_stream(&stream, 0xC0FFEEULL, BENCH_DOCS, BENCH_ITEMS);
    uint64_t gen_ms = ms_now() - t0;
    printf("流量生成: %llu ms, %zu 字节, 预期 %d 单 / %d 条品项\n",
           (unsigned long long)gen_ms, stream.n, BENCH_DOCS,
           BENCH_DOCS * BENCH_ITEMS);

    /* 2) 整段参考真值（不计时预算内，仅做对齐） */
    dg_commit_t* ref = (dg_commit_t*)calloc(BENCH_DOCS + 16, sizeof(dg_commit_t));
    dg_ref_ctx rc = {0};
    rc.out = ref; rc.out_cap = BENCH_DOCS + 16;
    dg_ref_parse(stream.p, stream.n, REF_SAFE, &rc);
    qsort(ref, rc.out_n, sizeof(dg_commit_t), cmp_id);
    printf("整段参考: 闭环 %zu 作废 %llu\n",
           rc.out_n, (unsigned long long)rc.aborts);

    /* 3) 流式状态机：混合粒度慢喂（逐字节/双字节/3/7/64 轮转） */
    bigcol k; memset(&k, 0, sizeof(k));
    dg_parser* p = dg_parser_new(0, NULL, bcommit, babort, &k);
    size_t pattern[] = {1, 1, 2, 1, 3, 1, 7, 1, 64, 1};
    size_t pi = 0, i = 0;
    uint64_t start = ms_now();
    while (i < stream.n) {
        size_t z = pattern[pi++ % (sizeof(pattern) / sizeof(pattern[0]))];
        if (z > stream.n - i) z = stream.n - i;
        dg_parser_feed(p, stream.p + i, z);
        i += z;
        if ((i & 0x3fff) == 0) dg_parser_feed(p, NULL, 0); /* 空块 */
    }
    dg_parser_finish(p);
    uint64_t wall = ms_now() - start;
    const dg_stats* st = dg_parser_stats(p);

    /* 4) 对齐核验 */
    qsort(k.c, k.n, sizeof(dg_commit_t), cmp_id);
    int mism = 0;
    if (k.n != rc.out_n) mism = 1;
    for (size_t j = 0; !mism && j < k.n; j++) {
        if (strcmp(k.c[j].id, ref[j].id)
            || k.c[j].digest != ref[j].digest
            || k.c[j].n_items != ref[j].n_items
            || k.c[j].gross_milli != ref[j].gross_milli
            || k.c[j].net_milli != ref[j].net_milli
            || k.c[j].max_class != ref[j].max_class)
            mism = 1;
    }
    long mb = rss_mb();
    double audit_ms = (double)st->audit_ns / 1e6;
    double total_ms = (double)st->total_ns / 1e6;
    double lex_ms = total_ms - audit_ms;

    printf("\n==== 流式状态机性能 ====\n");
    printf("总墙钟(含核账)   : %.3f ms  预算 %.0f ms  -> %s\n",
           total_ms, LIMIT_MS, total_ms <= LIMIT_MS ? "达标" : "超标");
    printf("外层 wall 计时   : %.3f ms\n", (double)wall);
    printf("词法/实体解码用时: %.3f ms\n", lex_ms);
    printf("尾签核账用时     : %.3f ms\n", audit_ms);
    printf("字节吞吐         : %.1f MB/s\n",
           (double)st->bytes / total_ms / 1000.0);
    printf("RSS 高点         : %ld MiB  预算 %d MiB -> %s\n",
           mb, LIMIT_RSS_MB, mb < LIMIT_RSS_MB ? "达标" : "超标");
    printf("闭环/作废/去重   : %llu / %llu / %llu\n",
           (unsigned long long)st->commits,
           (unsigned long long)st->aborts,
           (unsigned long long)st->dup_hits);
    printf("最大标签栈深     : %u（结构定深 %d），单单缓冲峰值 %u\n",
           st->max_depth, DG_STACK_CAP, st->stage_peak);
    printf("参考对齐         : %s\n", mism ? "失配" : "逐单逐字段一致");

    int fail = 0;
    if (total_ms > LIMIT_MS) fail = 1;
    if (mb >= LIMIT_RSS_MB) fail = 1;
    if (mism) fail = 1;
    if ((long long)k.n != (long long)rc.out_n) fail = 1;

    /* 5) 重播续读：同流再灌一遍，应全部命中去重，产出零新增 */
    uint64_t before = st->commits;
    for (size_t j = 0; j < stream.n; j++) dg_parser_feed(p, stream.p + j, 1);
    dg_parser_finish(p);
    printf("重播补灌         : 新增闭环 %llu，去重命中 %llu -> %s\n",
           (unsigned long long)(st->commits - before),
           (unsigned long long)st->dup_hits,
           st->commits == before ? "产出一致无差" : "出现重复产出(异常)");
    if (st->commits != before) fail = 1;

    dg_parser_free(p);
    dg_buf_free(&stream);
    free(ref);
    printf("\n==== 性能台 %s ====\n", fail ? "未通过" : "通过");
    return fail;
}
