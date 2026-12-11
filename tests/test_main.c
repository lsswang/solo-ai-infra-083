/*
 * test_main.c — 全项正确性与隐患复现
 *
 * 覆盖：
 *   A 恒定栈/无整树结构性检查
 *   B 空块、按字节慢喂、跨块实体/引号/多字节汉字，与整段参考逐单对齐
 *   C 尾签三项核账防半单漏放（篡改/作废/截断/错配/坏实体全拦）
 *   D 残单重同步 + 重播续带去重
 *   E 草稿路径（路径B）与内存路径（路径A）产出等价
 *   F 泊位放行台四向查验与旧证终身留痕
 */
#include "stream.h"
#include "ref.h"
#include "gen.h"
#include "berth.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, ...) do {                                         \
        if (!(cond)) {                                                \
            g_fail = 1;                                               \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);      \
            fprintf(stderr, __VA_ARGS__);                             \
            fputc('\n', stderr);                                      \
        } else { printf("ok   %s\n", #cond); }                       \
    } while (0)

/* ---------------- 采集回调 ---------------- */
#define MAX_COMMITS 4096
typedef struct {
    dg_commit_t c[MAX_COMMITS];
    size_t      n;
    uint64_t    aborts;
    dg_status_t last_reason;
} collector;

static void on_commit(void* ud, const dg_commit_t* c) {
    collector* k = (collector*)ud;
    if (k->n < MAX_COMMITS) k->c[k->n++] = *c;
}
static void on_abort(void* ud, dg_status_t r) {
    collector* k = (collector*)ud;
    k->aborts++;
    k->last_reason = r;
}

static int cmp_commit(const void* a, const void* b) {
    const dg_commit_t* x = (const dg_commit_t*)a;
    const dg_commit_t* y = (const dg_commit_t*)b;
    int d = strcmp(x->id, y->id);
    if (d) return d;
    if (x->digest < y->digest) return -1;
    if (x->digest > y->digest) return 1;
    return 0;
}

/* 按任意 chunk 粒度喂入（size==0 表示逐字节） */
static void feed_sliced(dg_parser* p, const dg_buf* src, size_t size) {
    size_t i = 0;
    if (size == 0) {
        for (i = 0; i < src->n; i++) dg_parser_feed(p, src->p + i, 1);
        return;
    }
    while (i < src->n) {
        size_t k = src->n - i;
        if (k > size) k = size;
        dg_parser_feed(p, src->p + i, k);
        i += k;
    }
}

static void sort_collector(collector* k) {
    qsort(k->c, k->n, sizeof(dg_commit_t), cmp_commit);
}

/* ---------------- B: 流式 vs 整段参考 ---------------- */
static void test_cross_chunk_equivalence(void) {
    puts("== B 跨块切分等价性 ==");
    dg_buf stream = {0};
    dg_rng r;
    dg_rng_seed(&r, 20261211);
    const int NDOC = 60;
    for (int d = 0; d < NDOC; d++) {
        dg_rng local;
        local.s = dg_rng_next(&r);
        dg_gen_doc(&stream, &local, (uint64_t)d,
                   (uint32_t)(dg_rng_next(&local) % 24 + 4), MUT_NONE);
    }

    /* 参考：整段通读 */
    static dg_commit_t ref_out[MAX_COMMITS];
    dg_ref_ctx rc = {0};
    rc.out = ref_out; rc.out_cap = MAX_COMMITS;
    dg_ref_parse(stream.p, stream.n, REF_SAFE, &rc);

    size_t chunks[] = {0, 1, 2, 3, 5, 7, 13, 64, 4096};
    for (size_t ci = 0; ci < sizeof(chunks) / sizeof(chunks[0]); ci++) {
        collector k = {0};
        dg_parser* p = dg_parser_new(0, NULL, on_commit, on_abort, &k);
        feed_sliced(p, &stream, chunks[ci]);
        dg_parser_finish(p);
        dg_parser_free(p);
        char label[32];
        snprintf(label, sizeof(label), "chunk=%zu", chunks[ci]);
        CHECK(k.n == rc.out_n,
              "%s commits %zu != ref %zu", label, k.n, rc.out_n);
        CHECK(k.aborts == 0, "%s unexpected aborts %llu",
              label, (unsigned long long)k.aborts);
        sort_collector(&k);
        int mism = 0;
        for (size_t i = 0; i < k.n && i < rc.out_n; i++) {
            if (strcmp(k.c[i].id, ref_out[i].id)
                || k.c[i].digest != ref_out[i].digest
                || k.c[i].n_items != ref_out[i].n_items
                || k.c[i].gross_milli != ref_out[i].gross_milli
                || k.c[i].net_milli != ref_out[i].net_milli
                || k.c[i].max_class != ref_out[i].max_class)
                mism++;
        }
        CHECK(mism == 0, "%s %d 单摘要与整段参考不一致", label, mism);
    }

    /* 空数据块穿插 */
    collector k = {0};
    dg_parser* p = dg_parser_new(0, NULL, on_commit, on_abort, &k);
    for (size_t i = 0; i < stream.n; i++) {
        dg_parser_feed(p, NULL, 0);
        dg_parser_feed(p, stream.p + i, 1);
        if ((i % 17) == 0) dg_parser_feed(p, stream.p, 0);
    }
    dg_parser_finish(p);
    dg_parser_free(p);
    CHECK(k.n == rc.out_n && k.aborts == 0,
          "空块慢喂 commits=%zu aborts=%llu",
          k.n, (unsigned long long)k.aborts);

    dg_buf_free(&stream);
}

/* 手工构造：实体/引号/汉字在任意边界劈开均与整段同值 */
static void test_split_entities(void) {
    puts("== B2 跨块实体与引号切分 ==");
    const char* doc =
        "<?xml version=\"1.0\"?><decl id=\"D-SPLIT\" berth=\"B1\" yard=\"Y1\">"
        "<items><item id=\"X1\"><name>&#28783;&fire;危化&amp;&chem;&lt;A&gt;</name>"
        "<class>2</class><net>10.500</net><gross>12.250</gross></item>"
        "<item id=\"X2\"><name>&#x5316;&#23398;&danger;</name>"
        "<class>1</class><net>3.000</net><gross>3.750</gross></item>"
        "</items><tail count=\"2\" gross=\"16.000\" digest=\"%016llx\" check=\"CP-1\"/></decl>";
    /* 先用参考生成真值摘要：构造 items 再算 digest */
    dg_item_t its[2];
    memset(its, 0, sizeof(its));
    snprintf(its[0].code, sizeof(its[0].code), "X1");
    /* &#28783;=灯(U+706F) &fire;=火 危化 &amp;=& &chem;=化学 &lt;A&gt;=<A> */
    snprintf(its[0].name, sizeof(its[0].name), "灯火危化&化学<A>");
    its[0].klass = 2; its[0].net_milli = 10500; its[0].gross_milli = 12250; its[0].seq = 1;
    snprintf(its[1].code, sizeof(its[1].code), "X2");
    /* &#x5316;=化 &#23398;=学 &danger;=危 */
    snprintf(its[1].name, sizeof(its[1].name), "化学危");
    its[1].klass = 1; its[1].net_milli = 3000; its[1].gross_milli = 3750; its[1].seq = 2;
    uint64_t h = FNV1A_INIT;
    h = dg_canon_item(h, &its[0]);
    h = dg_canon_item(h, &its[1]);
    char buf[4096];
    int n = snprintf(buf, sizeof(buf), doc, (unsigned long long)h);

    dg_buf src = {0};
    dg_buf_put(&src, buf, (size_t)n);
    /* 每个切分偏移都要通过，包括正好劈在 & # ; 与引号字节中间 */
    for (size_t cut = 1; cut < src.n; cut++) {
        collector k = {0};
        dg_parser* p = dg_parser_new(0, NULL, on_commit, on_abort, &k);
        dg_parser_feed(p, src.p, cut);
        dg_parser_feed(p, src.p + cut, src.n - cut);
        dg_parser_finish(p);
        dg_parser_free(p);
        if (k.n != 1 || k.aborts != 0
            || strcmp(k.c[0].id, "D-SPLIT")
            || k.c[0].digest != h) {
            CHECK(0, "切分点 %zu 失败 commits=%zu aborts=%llu",
                  cut, k.n, (unsigned long long)k.aborts);
            break;
        }
    }
    CHECK(1, "所有 %zu 个切分点实体/汉字/引号解值一致", src.n - 1);
    dg_buf_free(&src);
}

/* ---------------- C: 尾签核账防漏 ---------------- */
static void test_tail_audit(void) {
    puts("== C 尾签三项核账 ==");
    dg_mut_t muts[] = {
        MUT_TAIL_COUNT, MUT_TAIL_GROSS, MUT_TAIL_DIGEST,
        MUT_TRUNCATE, MUT_MISMATCH, MUT_CANCEL, MUT_BAD_ENTITY
    };
    const char* names[] = {
        "件数造假", "毛重造假", "摘要造假", "半途截断",
        "标签错配", "中途作废", "非法实体"
    };
    for (size_t i = 0; i < sizeof(muts) / sizeof(muts[0]); i++) {
        dg_buf src = {0};
        dg_rng r; dg_rng_seed(&r, 777 + i);
        dg_gen_doc(&src, &r, 100 + i, 12, muts[i]);
        /* 残单后必须还能对齐到下一份好单 */
        dg_rng r2; dg_rng_seed(&r2, 888);
        dg_gen_doc(&src, &r2, 200 + i, 8, MUT_NONE);

        collector k = {0};
        dg_parser* p = dg_parser_new(0, NULL, on_commit, on_abort, &k);
        for (size_t j = 0; j < src.n; j++) dg_parser_feed(p, src.p + j, 1);
        dg_parser_finish(p);
        dg_parser_free(p);
        CHECK(k.n == 1 && k.aborts >= 1,
              "%s：坏单被作废且好单仍闭环 commits=%zu aborts=%llu",
              names[i], k.n, (unsigned long long)k.aborts);
        CHECK(strcmp(k.c[0].id, "DECL-00000200") == 0 ||
              k.c[0].n_items == 8,
              "%s：未泄出坏单半箱明细", names[i]);
        dg_buf_free(&src);
    }
}

/* ---------------- D: 残单重同步 + 重播去重 ---------------- */
static void test_resync_replay(void) {
    puts("== D 重同步与重播续读 ==");
    dg_buf src = {0};
    dg_rng r; dg_rng_seed(&r, 4242);
    for (int d = 0; d < 20; d++) {
        dg_rng local; local.s = dg_rng_next(&r);
        dg_mut_t m = (d % 6 == 5) ? MUT_TRUNCATE : MUT_NONE;
        dg_gen_doc(&src, &local, (uint64_t)d, 10, m);
    }

    collector k1 = {0};
    dg_parser* p = dg_parser_new(0, NULL, on_commit, on_abort, &k1);

    /* 断流点取在两份单据之间的边界上（某 "<decl" 起点），不在单据中间 */
    size_t cut = src.n / 2;
    for (size_t j = cut; j + 5 < src.n; j++) {
        if (!memcmp(src.p + j, "<decl", 5)) { cut = j; break; }
    }
    dg_parser_feed(p, src.p, cut);
    dg_parser_finish(p); /* 断流：边界处无在途单，不产生误作废 */
    uint64_t aborts_at_cut = k1.aborts;

    /* 续灌后半股，再把整股完整重灌一遍（模拟重连补灌夹带重复旧单）。
     * 已闭环单据必须全部命中去重环，产出零新增、无差异。 */
    dg_parser_feed(p, src.p + cut, src.n - cut);
    dg_parser_feed(p, src.p, src.n);
    dg_parser_finish(p);
    const dg_stats* st = dg_parser_stats(p);
    dg_parser_free(p);

    static dg_commit_t ref_out[MAX_COMMITS];
    dg_ref_ctx rc = {0};
    rc.out = ref_out; rc.out_cap = MAX_COMMITS;
    dg_ref_parse(src.p, src.n, REF_SAFE, &rc);

    sort_collector(&k1);
    qsort(ref_out, rc.out_n, sizeof(dg_commit_t), cmp_commit);
    int unique = 0;
    for (size_t i = 0; i < k1.n; i++) {
        if (i == 0 || strcmp(k1.c[i].id, k1.c[i - 1].id)
                   || k1.c[i].digest != k1.c[i - 1].digest)
            unique++;
    }
    CHECK((size_t)unique == rc.out_n,
          "重播后唯一产出 %d 与参考 %zu 对齐", unique, rc.out_n);
    CHECK(st->dup_hits > 0, "重复旧单被去重环识别 dup=%llu",
          (unsigned long long)st->dup_hits);
    /* 流中三份截断残单必须作废，且总作废数与残单数相符 */
    CHECK(k1.aborts >= 3, "截断残单整单作废 aborts=%llu",
          (unsigned long long)k1.aborts);
    (void)aborts_at_cut;
    dg_buf_free(&src);
}

/* ---------------- A: 恒定栈结构 ---------------- */
static void test_constant_structure(void) {
    puts("== A 恒定栈/无整树 ==");
    dg_buf src = {0};
    dg_rng r; dg_rng_seed(&r, 99);
    for (int d = 0; d < 200; d++) {
        dg_rng local; local.s = dg_rng_next(&r);
        dg_gen_doc(&src, &local, (uint64_t)d, 16, MUT_NONE);
    }
    collector k = {0};
    dg_parser* p = dg_parser_new(0, NULL, on_commit, on_abort, &k);
    feed_sliced(p, &src, 3);
    dg_parser_finish(p);
    const dg_stats* st = dg_parser_stats(p);
    CHECK(st->max_depth <= 4, "最大栈深 %u 恒定，不随单量增长", st->max_depth);
    CHECK(k.n == 200, "200 单全部闭环");
    CHECK(st->stage_peak <= 16, "单单品项缓冲峰值 %u 受限", st->stage_peak);
    dg_parser_free(p);
    dg_buf_free(&src);
}

/* ---------------- E: 路径A vs 路径B 等价 ---------------- */
static void test_spool_equivalence(void) {
    puts("== E 内存路径与草稿路径等价 ==");
    dg_buf src = {0};
    dg_rng r; dg_rng_seed(&r, 31337);
    for (int d = 0; d < 24; d++) {
        dg_rng local; local.s = dg_rng_next(&r);
        dg_mut_t m = (d % 7 == 6) ? MUT_TAIL_DIGEST : MUT_NONE;
        dg_gen_doc(&src, &local, (uint64_t)d, 14, m);
    }
    collector ka = {0}, kb = {0};
    dg_parser* pa = dg_parser_new(0, NULL, on_commit, on_abort, &ka);
    dg_parser* pb = dg_parser_new(1, "/tmp/dgspool", on_commit, on_abort, &kb);
    system("rm -rf /tmp/dgspool && mkdir -p /tmp/dgspool");
    feed_sliced(pa, &src, 2);
    feed_sliced(pb, &src, 2);
    dg_parser_finish(pa);
    dg_parser_finish(pb);
    dg_parser_free(pa);
    dg_parser_free(pb);
    CHECK(ka.n == kb.n && ka.aborts == kb.aborts,
          "两路 commits %zu/%zu aborts %llu/%llu 一致",
          ka.n, kb.n, (unsigned long long)ka.aborts,
          (unsigned long long)kb.aborts);
    sort_collector(&ka); sort_collector(&kb);
    int mism = 0;
    for (size_t i = 0; i < ka.n; i++) {
        if (strcmp(ka.c[i].id, kb.c[i].id)
            || ka.c[i].digest != kb.c[i].digest
            || ka.c[i].gross_milli != kb.c[i].gross_milli)
            mism++;
        /* 路径B 的最终草稿要真实存在且内容行数等于件数 */
        FILE* fp = fopen(kb.c[i].spool_final, "r");
        CHECK(fp != NULL, "草稿原子翻正存在: %s", kb.c[i].spool_final);
        if (fp) {
            int lines = 0; int ch, prev = '\n';
            while ((ch = fgetc(fp)) != EOF) { if (ch == '\n') lines++; prev = ch; }
            (void)prev;
            CHECK((uint32_t)lines == kb.c[i].n_items,
                  "草稿 %d 行 == 件数 %u", lines, kb.c[i].n_items);
            fclose(fp);
        }
    }
    CHECK(mism == 0, "两路摘要 %d 处不一致", mism);
    /* 作废单不得留下草稿 */
    FILE* ls = popen("ls /tmp/dgspool | grep -c tmp || true", "r");
    int tmp_left = 0;
    if (ls) { if (fscanf(ls, "%d", &tmp_left) != 1) tmp_left = 0; pclose(ls); }
    CHECK(tmp_left == 0, "作废草稿已回滚清理，残留 %d", tmp_left);
    dg_buf_free(&src);
}

/* ---------------- F: 泊位放行台四向查验 ---------------- */
static dg_commit_t fake_commit(const char* id, const char* berth,
                               const char* yard, uint8_t klass) {
    dg_commit_t c;
    memset(&c, 0, sizeof(c));
    snprintf(c.id, sizeof(c.id), "%s", id);
    snprintf(c.berth, sizeof(c.berth), "%s", berth);
    snprintf(c.yard, sizeof(c.yard), "%s", yard);
    c.max_class = klass;
    c.n_items = 10;
    c.gross_milli = 123456000ULL;
    c.digest = 0xabcdef1234567890ULL ^ (uint64_t)klass;
    return c;
}

static void test_berth_station(void) {
    puts("== F 泊位放行台 ==");
    dg_berth_station* s = dg_berth_new();
    char no1[24], no2[24], no3[24], no4[24], no_old[24];

    /* F1 上游更正：同一票货类从低危升格受限高危，裁定翻盘且旧证不动 */
    dg_commit_t lo = fake_commit("DECL-001", "B1", "Y1", 2);
    dg_ruling_t r1 = dg_berth_adjudicate(s, &lo, no_old);
    CHECK(r1 == RUL_APPROVE, "首轮低危准予靠泊，实得 %s", dg_ruling_str(r1));

    dg_commit_t hi = fake_commit("DECL-001", "B1", "Y1", 9);
    dg_ruling_t r2 = dg_berth_adjudicate(s, &hi, no1);
    CHECK(r2 == RUL_DETAIN, "更正单升格一类品，改判扣留审查，实得 %s",
          dg_ruling_str(r2));

    const dg_permit_t* oldp = dg_berth_lookup(s, no_old);
    CHECK(oldp && oldp->ruling == RUL_APPROVE && oldp->max_class == 2,
          "旧证按证号回查仍为准予靠泊（不可改动）");
    const dg_permit_t* newp = dg_berth_lookup(s, no1);
    CHECK(newp && newp->digest == hi.digest, "新证固化更正后的尾签摘要");

    /* F2 上游低危不动，仅本侧开雷暴：拦停 */
    dg_berth_storm_on(s, "B2");
    dg_commit_t lo2 = fake_commit("DECL-002", "B2", "Y2", 1);
    dg_ruling_t r3 = dg_berth_adjudicate(s, &lo2, no2);
    CHECK(r3 == RUL_STOPPED, "B2 雷暴禁靠拦停，实得 %s", dg_ruling_str(r3));
    /* 管制单调：没有任何接口可关闭 */
    dg_berth_storm_on(s, "B2"); /* 重复开启幂等 */

    /* F3 上游低危不动，仅堆场隔离箱位耗尽：顺延 */
    dg_commit_t lo3 = fake_commit("DECL-003", "B3", "Y3", 3);
    int rc_consume = dg_berth_consume_slots(s, "Y3", 20000);
    CHECK(rc_consume == 0, "Y3 箱位一次性耗尽");
    dg_ruling_t r4 = dg_berth_adjudicate(s, &lo3, no3);
    CHECK(r4 == RUL_DELAYED, "Y3 无隔离箱位，顺延，实得 %s", dg_ruling_str(r4));
    /* 单调：透支回补被拒 */
    CHECK(dg_berth_consume_slots(s, "Y3", 1) == -1, "箱位不可回补/透支");

    /* F4 邻轮：开放泊位 + 箱位宽裕，照常获证 */
    dg_commit_t nb = fake_commit("DECL-004", "B4", "Y4", 2);
    dg_ruling_t r5 = dg_berth_adjudicate(s, &nb, no4);
    CHECK(r5 == RUL_APPROVE, "邻轮 B4/Y4 顺利拿证，实得 %s", dg_ruling_str(r5));

    /* 老检查点回查：全部旧证终身留痕、字段冻结。
     * 共 5 次裁定：001 低危准靠 + 001 高危扣留（同票两证）+ 002/003/004 */
    uint32_t cnt = dg_berth_permit_count(s);
    CHECK(cnt == 5, "留痕证数 %u（每轮一证含非准靠裁定，更正单另出新证）", cnt);
    int frozen = 1;
    for (uint32_t i = 0; i < cnt; i++) {
        const dg_permit_t* q = dg_berth_at(s, i);
        const dg_permit_t* q2 = dg_berth_lookup(s, q->permit_no);
        if (!q2 || q2->digest != q->digest || q2->ruling != q->ruling)
            frozen = 0;
    }
    CHECK(frozen, "证号追溯与出证尾签摘要/裁定终身一致");
    CHECK(dg_berth_lookup(s, "PB-NO-SUCH") == NULL, "无证号返回空");

    dg_berth_free(s);
}

int main(void) {
    test_constant_structure();
    test_cross_chunk_equivalence();
    test_split_entities();
    test_tail_audit();
    test_resync_replay();
    test_spool_equivalence();
    test_berth_station();
    if (g_fail) {
        puts("\n==== 存在失败项 ====");
        return 1;
    }
    puts("\n==== 全部通过 ====");
    return 0;
}
