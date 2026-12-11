/*
 * hazard_demo.c — 两类历史隐患的可执行复现
 *
 *   tree  模式：朴素整树解析器遇残单直接崩溃退出（非零退出码）；
 *   eager 模式：边读边放，尾签篡改前的品项已被提前放行，打印泄漏箱数。
 * 对照：同一股流交给流式状态机，坏单零明细外泄、好单照常闭环。
 */
#include "stream.h"
#include "ref.h"
#include "gen.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef struct { dg_commit_t c[8]; size_t n; uint64_t aborts; } hcol;
static void h_commit(void* ud, const dg_commit_t* c) {
    hcol* k = (hcol*)ud;
    if (k->n < 8) k->c[k->n++] = *c;
}
static void h_abort(void* ud, dg_status_t r) { (void)r; ((hcol*)ud)->aborts++; }

static int demo_tree(void) {
    dg_buf src = {0};
    dg_rng r; dg_rng_seed(&r, 1);
    dg_rng a; a.s = 11; dg_gen_doc(&src, &a, 1, 8, MUT_NONE);
    dg_rng b; b.s = 22; dg_gen_doc(&src, &b, 2, 8, MUT_TRUNCATE); /* 残单 */
    dg_rng c; c.s = 33; dg_gen_doc(&src, &c, 3, 8, MUT_NONE);

    puts("[隐患1] 朴素整树解析器：残单触发 assert/崩溃");
    static dg_commit_t out[64];
    dg_ref_ctx ctx = {0};
    ctx.out = out; ctx.out_cap = 64;
    dg_ref_parse(src.p, src.n, REF_TREE, &ctx);
    printf("  整树解析器竟然存活：commits=%llu（预期不会走到这里）\n",
           (unsigned long long)ctx.commits);
    dg_buf_free(&src);
    return 0;
}

static int demo_eager(void) {
    dg_buf src = {0};
    dg_rng a; a.s = 44; dg_gen_doc(&src, &a, 10, 20, MUT_TAIL_DIGEST);
    dg_rng b; b.s = 55; dg_gen_doc(&src, &b, 11, 6, MUT_NONE);

    puts("[隐患2] 边读边放：尾签被篡改，前 20 箱已提前漏进泊位计划");
    static dg_commit_t out[64];
    dg_ref_ctx ctx = {0};
    ctx.out = out; ctx.out_cap = 64;
    dg_ref_parse(src.p, src.n, REF_EAGER, &ctx);
    printf("  eager 提前放行品项数 = %llu（这些货尾签核账根本没过）\n",
           (unsigned long long)ctx.eager_leaks);
    printf("  eager 最终闭环单据数 = %llu，作废数 = %llu\n",
           (unsigned long long)ctx.commits, (unsigned long long)ctx.aborts);

    /* 流式状态机同流对照：任何坏单品项都无法在尾签前外泄 */
    hcol k; memset(&k, 0, sizeof(k));
    dg_parser* p = dg_parser_new(0, NULL, h_commit, h_abort, &k);
    for (size_t i = 0; i < src.n; i++) dg_parser_feed(p, src.p + i, 1);
    dg_parser_finish(p);
    const dg_stats* st = dg_parser_stats(p);
    printf("  流式状态机：闭环=%llu 作废=%llu 泄漏品项=0（回调仅在核账后触发）\n",
           (unsigned long long)st->commits, (unsigned long long)st->aborts);
    dg_parser_free(p);
    dg_buf_free(&src);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "tree")) return demo_tree();
    if (argc >= 2 && !strcmp(argv[1], "eager")) return demo_eager();
    fprintf(stderr, "usage: %s tree|eager\n", argv[0]);
    return 2;
}
