/*
 * gen.c — 确定性报文生成
 */
#include "gen.h"

void dg_rng_seed(dg_rng* r, uint64_t seed) {
    r->s = seed ? seed : 0x9e3779b97f4a7c15ULL;
}

static const char* const CLASS_NAME_ZH[] = {
    "氧化剂", "压缩气体", "易燃液体", "易燃固体",
    "毒害品", "腐蚀品", "放射性物品", "杂项危险物", "受限高危"
};

/* 往 name 文本中混入实体：数字实体、命名实体与尖括号实体，
 * 并刻意让部分实体横跨后续按字节切分的边界（切分由喂入端负责）。 */
static void gen_item_name(dg_buf* b, dg_rng* r, uint32_t seq) {
    uint32_t pick = (uint32_t)(dg_rng_next(r) % 9);
    dg_buf_putf(b, "%s", CLASS_NAME_ZH[pick]);
    dg_buf_putf(b, "-%u-", seq);
    uint64_t k = dg_rng_next(r) % 5;
    if (k == 0)      dg_buf_puts(b, "&#28783;");                  /* 火 单码点 */
    else if (k == 1) dg_buf_puts(b, "&fire;&danger;");           /* 命名实体 */
    else if (k == 2) dg_buf_puts(b, "&#x5316;&#23398;");         /* 十六进制/十进制混 */
    else if (k == 3) dg_buf_puts(b, "&chem;&lt;T&gt;");          /* 多码点+尖括号 */
    else             dg_buf_puts(b, "危化&amp;品");               /* 原样 & */
}

/* 与 dg_entity_decode 同构的实体解码，供生成端计算真值摘要 */
static int gen_entity(const char* name, int n, dg_buf* out) {
    uint8_t tmp[16];
    int on;
    if (dg_entity_decode((const uint8_t*)name, n, tmp, sizeof(tmp), &on))
        return -1;
    return dg_buf_put(out, tmp, (size_t)on);
}

/* 解码一段生成出来的文本（含实体），返回纯 UTF-8 真值 */
static int gen_decode(const char* s, size_t n, dg_buf* out) {
    size_t i = 0;
    while (i < n) {
        if (s[i] == '&') {
            size_t j = i + 1;
            while (j < n && s[j] != ';') j++;
            if (j >= n) return -1;
            if (gen_entity(s + i + 1, (int)(j - i - 1), out)) return -1;
            i = j + 1;
        } else {
            if (dg_buf_put(out, s + i, 1)) return -1;
            i++;
        }
    }
    return 0;
}

void dg_gen_doc(dg_buf* out, const dg_rng* rng_in, uint64_t doc_idx,
                uint32_t n_items, dg_mut_t mut) {
    dg_rng r = *rng_in;
    dg_item_t* its = (dg_item_t*)calloc(n_items, sizeof(dg_item_t));
    /* 每条 item 各自的原始（含实体）名字，避免共用单缓冲被末条覆盖 */
    dg_buf* raw_names = (dg_buf*)calloc(n_items, sizeof(dg_buf));
    dg_buf xml = {0};

    for (uint32_t i = 0; i < n_items; i++) {
        gen_item_name(&raw_names[i], &r, i + 1);
        dg_buf dec_name = {0};
        gen_decode((const char*)raw_names[i].p, raw_names[i].n, &dec_name);

        its[i].seq = i + 1;
        snprintf(its[i].code, sizeof(its[i].code), "DG%05lu-%03u",
                 (unsigned long)(doc_idx % 100000), i + 1);
        snprintf(its[i].name, sizeof(its[i].name), "%.*s",
                 (int)(dec_name.n > DG_NAME_CAP - 1 ? DG_NAME_CAP - 1 : dec_name.n),
                 dec_name.p);
        dg_buf_free(&dec_name);
        its[i].klass = (uint8_t)(dg_rng_next(&r) % 3 + 1); /* 1..3 低危为主 */
        if ((dg_rng_next(&r) & 31) == 0) its[i].klass = 9; /* 偶发高危 */
        its[i].net_milli = (dg_rng_next(&r) % 500000) + 1000;
        its[i].gross_milli = its[i].net_milli
                           + (dg_rng_next(&r) % 50000) + 100;
    }

    uint64_t digest = FNV1A_INIT;
    uint64_t sum_gross = 0, sum_net = 0;
    uint8_t max_class = 0;
    for (uint32_t i = 0; i < n_items; i++) {
        digest = dg_canon_item(digest, &its[i]);
        sum_gross += its[i].gross_milli;
        sum_net += its[i].net_milli;
        if (its[i].klass > max_class) max_class = its[i].klass;
    }
    (void)sum_net; (void)max_class;

    char berth[16], yard[16], check[32], did[DG_ID_CAP];
    snprintf(berth, sizeof(berth), "B%u", (unsigned)(doc_idx % 6 + 1));
    snprintf(yard, sizeof(yard), "Y%u", (unsigned)(doc_idx % 4 + 1));
    snprintf(check, sizeof(check), "CP-%04lu", (unsigned long)(doc_idx % 200));
    snprintf(did, sizeof(did), "DECL-%08lu", (unsigned long)doc_idx);

    /* 尾签造假值仍保持词法合法，确保问题只能由核账环节拦下 */
    uint32_t t_count = n_items + (mut == MUT_TAIL_COUNT ? 1 : 0);
    uint64_t t_gross = sum_gross + (mut == MUT_TAIL_GROSS ? 999000ULL : 0);
    uint64_t t_digest = digest ^ (mut == MUT_TAIL_DIGEST ? 0xdeadULL : 0);

    dg_buf_putf(&xml, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n");
    dg_buf_putf(&xml, "<decl id=\"%s\" berth=\"%s\" yard=\"%s\">\n", did, berth, yard);
    if (mut == MUT_CANCEL) dg_buf_puts(&xml, "  <cancel/>\n");
    dg_buf_puts(&xml, "  <items>\n");
    for (uint32_t i = 0; i < n_items; i++) {
        dg_buf_putf(&xml, "    <item id=\"%s\">\n", its[i].code);
        dg_buf_puts(&xml, "      <name>");
        dg_buf_put(&xml, raw_names[i].p, raw_names[i].n);
        dg_buf_puts(&xml, "</name>\n");
        dg_buf_putf(&xml, "      <class>%u</class>\n", (unsigned)its[i].klass);
        dg_buf_putf(&xml, "      <net>%llu.%03llu</net>\n",
                    (unsigned long long)(its[i].net_milli / 1000),
                    (unsigned long long)(its[i].net_milli % 1000));
        dg_buf_putf(&xml, "      <gross>%llu.%03llu",
                    (unsigned long long)(its[i].gross_milli / 1000),
                    (unsigned long long)(its[i].gross_milli % 1000));
        if (mut == MUT_MISMATCH && i == n_items / 2)
            dg_buf_puts(&xml, "</net>\n");
        else
            dg_buf_puts(&xml, "</gross>\n");
        dg_buf_puts(&xml, "    </item>\n");
        if (mut == MUT_BAD_ENTITY && i == 0)
            dg_buf_puts(&xml, "    <name>&bogus_unknown_entity;</name>\n");
    }
    dg_buf_puts(&xml, "  </items>\n");
    dg_buf_putf(&xml,
        "  <tail count=\"%u\" gross=\"%llu.%03llu\" digest=\"%016llx\" check=\"%s\"/>\n",
        t_count,
        (unsigned long long)(t_gross / 1000),
        (unsigned long long)(t_gross % 1000),
        (unsigned long long)t_digest, check);
    dg_buf_puts(&xml, "</decl>\n");

    if (mut == MUT_TRUNCATE) {
        size_t cut = xml.n * 2 / 3;
        cut += (size_t)(dg_rng_next(&r) % (xml.n / 8 + 1));
        if (cut > xml.n) cut = xml.n;
        dg_buf_put(out, xml.p, cut); /* 残单：根标签永不闭合 */
    } else {
        dg_buf_put(out, xml.p, xml.n);
    }

    for (uint32_t i = 0; i < n_items; i++) dg_buf_free(&raw_names[i]);
    free(raw_names);
    free(its);
    dg_buf_free(&xml);
}

void dg_gen_truth_of(const dg_rng* rng_in, uint64_t doc_idx,
                     uint32_t n_items, dg_gen_truth* t) {
    dg_rng r = *rng_in;
    memset(t, 0, sizeof(*t));
    t->n_items = n_items;
    dg_buf raw_name = {0}, dec_name = {0};
    uint64_t digest = FNV1A_INIT;
    for (uint32_t i = 0; i < n_items; i++) {
        raw_name.n = dec_name.n = 0;
        gen_item_name(&raw_name, &r, i + 1);
        gen_decode((const char*)raw_name.p, raw_name.n, &dec_name);
        dg_item_t* it = &t->items[i];
        it->seq = i + 1;
        snprintf(it->code, sizeof(it->code), "DG%05lu-%03u",
                 (unsigned long)(doc_idx % 100000), i + 1);
        snprintf(it->name, sizeof(it->name), "%.*s",
                 (int)(dec_name.n > DG_NAME_CAP - 1 ? DG_NAME_CAP - 1 : dec_name.n),
                 dec_name.p);
        it->klass = (uint8_t)(dg_rng_next(&r) % 3 + 1);
        if ((dg_rng_next(&r) & 31) == 0) it->klass = 9;
        it->net_milli = (dg_rng_next(&r) % 500000) + 1000;
        it->gross_milli = it->net_milli + (dg_rng_next(&r) % 50000) + 100;
        digest = dg_canon_item(digest, it);
        t->sum_gross += it->gross_milli;
        t->sum_net += it->net_milli;
        if (it->klass > t->max_class) t->max_class = it->klass;
    }
    t->digest = digest;
    dg_buf_free(&raw_name);
    dg_buf_free(&dec_name);
}

void dg_gen_bench_stream(dg_buf* out, uint64_t seed, uint32_t docs,
                         uint32_t items_each) {
    dg_rng r;
    dg_rng_seed(&r, seed);
    static const dg_mut_t cycle[] = {
        MUT_NONE, MUT_NONE, MUT_NONE, MUT_NONE, MUT_TAIL_DIGEST,
        MUT_NONE, MUT_NONE, MUT_TAIL_COUNT, MUT_NONE, MUT_NONE,
        MUT_TAIL_GROSS, MUT_NONE, MUT_TRUNCATE, MUT_NONE, MUT_NONE,
        MUT_MISMATCH, MUT_NONE, MUT_CANCEL, MUT_NONE, MUT_BAD_ENTITY
    };
    for (uint32_t d = 0; d < docs; d++) {
        dg_mut_t mut = cycle[d % (sizeof(cycle) / sizeof(cycle[0]))];
        dg_rng local;
        local.s = dg_rng_next(&r);
        dg_gen_doc(out, &local, d, items_each, mut);
        if ((d & 7) == 3) dg_buf_puts(out, "\n  \n\t"); /* 空数据块式空白 */
    }
}
