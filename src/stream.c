/*
 * stream.c — 流式属性状态机实现
 *
 * 内存形态：解析器结构体一次 calloc，内含定深标签栈、定长字段缓冲、
 * 定长品项暂存区与去重环；任何计数器都不按累计单据数扩张。
 */
#include "stream.h"
#include <time.h>

enum {
    S_GAP,            /* 块间空隙 / 残单重同步扫描 */
    S_LT,             /* 刚读到 '<' */
    S_BANG,           /* '<!' 首字节判定 */
    S_DASH1, S_COMMENT, S_COMMENT_D1, S_COMMENT_D2,
    S_PI, S_PI_GT,    /* <?...?> */
    S_OPEN_NAME, S_CLOSE_NAME,
    S_AFTER_TAG,      /* 标签 '>' 之后、元素内部 */
    S_ATTR_NAME, S_ATTR_AFTER_NAME, S_ATTR_EQ,
    S_ATTR_Q1, S_ATTR_Q2,
    S_LEAF_TEXT,
    S_ENT_TEXT, S_ENT_ATTR
};

typedef struct { uint8_t id; } frame_t;

typedef struct {
    int      have_count, have_gross, have_digest;
    uint32_t count;
    uint64_t gross;
    uint64_t digest;
} tail_snap;

struct dg_parser {
    /* --- 状态机 --- */
    uint8_t  state;
    int      sc;                 /* 自闭合悬停 '/' */
    int      resync_n;           /* GAP 中 "<decl" 已匹配长度 */
    uint8_t  tagname[DG_TAGNAME_CAP];
    int      tn_n;
    uint8_t  attr_key[DG_TAGNAME_CAP];
    int      ak_n;
    uint8_t  attr_val[DG_ATTR_CAP];
    int      av_n;
    uint8_t  text[DG_TEXT_CAP];
    int      tx_n;
    uint8_t  ent[DG_ENT_CAP];
    int      ent_n;
    int      ent_target;         /* 0=text 1=attr */
    uint8_t  ent_quote;          /* 属性实体所属引号 */

    /* --- 定深标签栈 --- */
    frame_t  stack[DG_STACK_CAP];
    int      depth;

    /* --- 单单累加摘要 --- */
    int      in_doc;
    int      tail_ok;
    char     d_id[DG_ID_CAP], d_berth[16], d_yard[16];
    uint32_t n_items;
    uint64_t sum_gross, sum_net;
    uint8_t  max_class;
    uint64_t digest;
    dg_item_t cur;
    int      have_item;
    tail_snap tail;

    /* 路径A：定长在途品项缓冲 */
    dg_item_t stage[DG_STAGE_CAP];

    /* 重播去重定长环：仅记 id+摘要，覆盖式 */
    struct { char id[DG_ID_CAP]; uint64_t digest; uint8_t used; } ring[DG_RING_CAP];
    uint64_t ring_count;

    /* 路径B：草稿区 */
    int      spool;
    char     spool_dir[256];
    FILE*    spool_fp;
    char     spool_tmp[320];
    char     spool_fin[320];

    /* --- 回调 --- */
    dg_commit_fn on_commit;
    dg_abort_fn  on_abort;
    void*        ud;

    dg_stats st;
};

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

const char* dg_strerror(dg_status_t s) {
    static const char* m[] = {
        "ok", "truncated", "tag-mismatch", "tail-audit-mismatch",
        "no-valid-tail", "declaration-canceled", "bad-entity",
        "stack-depth-exceeded", "stage-cap-exceeded", "buffer-overflow",
        "bad-number"
    };
    return m[(int)s];
}

static int tag_id_of(const uint8_t* s, int n) {
    struct { const char* k; int id; } tab[] = {
        { "decl", TAG_DECL }, { "items", TAG_ITEMS }, { "item", TAG_ITEM },
        { "name", TAG_NAME }, { "class", TAG_CLASS }, { "net", TAG_NET },
        { "gross", TAG_GROSS }, { "tail", TAG_TAIL }, { "cancel", TAG_CANCEL }
    };
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if ((int)strlen(tab[i].k) == n && memcmp(s, tab[i].k, (size_t)n) == 0)
            return tab[i].id;
    return TAG_UNK;
}

static int is_leaf_id(int id) {
    return id == TAG_NAME || id == TAG_CLASS || id == TAG_NET || id == TAG_GROSS;
}

dg_parser* dg_parser_new(int spool, const char* spool_dir,
                         dg_commit_fn on_commit, dg_abort_fn on_abort,
                         void* ud) {
    dg_parser* p = (dg_parser*)calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->state = S_GAP;
    p->on_commit = on_commit;
    p->on_abort = on_abort;
    p->ud = ud;
    p->spool = spool ? 1 : 0;
    if (spool_dir) {
        snprintf(p->spool_dir, sizeof(p->spool_dir), "%s", spool_dir);
    } else if (p->spool) {
        snprintf(p->spool_dir, sizeof(p->spool_dir), "%s", "/tmp");
    }
    return p;
}

static void spool_cleanup(dg_parser* p, int finalize) {
    if (!p->spool_fp) return;
    FILE* fp = p->spool_fp;
    p->spool_fp = NULL;
    fflush(fp);
    fclose(fp);
    if (finalize) rename(p->spool_tmp, p->spool_fin); /* 同目录原子翻正 */
    else          remove(p->spool_tmp);               /* 作废回滚清理 */
}

static void reset_doc(dg_parser* p) {
    p->in_doc = 1;
    p->tail_ok = 0;
    p->n_items = 0;
    p->sum_gross = p->sum_net = 0;
    p->max_class = 0;
    p->digest = FNV1A_INIT;
    p->have_item = 0;
    memset(&p->cur, 0, sizeof(p->cur));
    memset(&p->tail, 0, sizeof(p->tail));
    p->d_id[0] = p->d_berth[0] = p->d_yard[0] = 0;
    p->spool_fp = NULL;
    p->spool_tmp[0] = p->spool_fin[0] = 0;
}

/* 整单作废：不吐出任何半单明细，状态机退回 GAP 向后对齐下一份起点 */
static void abort_doc(dg_parser* p, dg_status_t reason) {
    if (p->in_doc) {
        spool_cleanup(p, 0);
        p->st.aborts++;
        if (p->on_abort) p->on_abort(p->ud, reason);
    }
    p->in_doc = 0;
    p->depth = 0;
    p->state = S_GAP;
    p->resync_n = 0;
    p->tn_n = p->tx_n = p->av_n = p->ak_n = p->ent_n = 0;
}

static void attr_capture(dg_parser* p) {
    uint8_t top = p->depth ? p->stack[p->depth - 1].id : TAG_UNK;
    const char* k = (const char*)p->attr_key;
    const char* v = (const char*)p->attr_val;
    size_t vn = (size_t)p->av_n;
    if (top == TAG_DECL) {
        if (!strcmp(k, "id")) snprintf(p->d_id, sizeof(p->d_id), "%.*s", (int)vn, v);
        else if (!strcmp(k, "berth")) snprintf(p->d_berth, sizeof(p->d_berth), "%.*s", (int)vn, v);
        else if (!strcmp(k, "yard")) snprintf(p->d_yard, sizeof(p->d_yard), "%.*s", (int)vn, v);
    } else if (top == TAG_ITEM) {
        if (!strcmp(k, "id")) snprintf(p->cur.code, sizeof(p->cur.code), "%.*s", (int)vn, v);
    }
}

/* 尾签三项核账：件数、毛重、规范化摘要，任一不符即整单作废 */
static int audit_tail(dg_parser* p, uint32_t t_count, uint64_t t_gross,
                      uint64_t t_digest) {
    uint64_t t0 = now_ns();
    int ok = (t_count == p->n_items)
          && (t_gross == p->sum_gross)
          && (t_digest == p->digest);
    p->st.audit_ns += now_ns() - t0;
    return ok;
}

static void commit_doc(dg_parser* p) {
    /* 重播去重：同 id 同摘要视为断流重连补灌的旧单，产出保持一致无差 */
    for (int i = 0; i < DG_RING_CAP; i++) {
        if (p->ring[i].used
            && strcmp(p->ring[i].id, p->d_id) == 0
            && p->ring[i].digest == p->digest) {
            p->st.dup_hits++;
            spool_cleanup(p, 0); /* 重复草稿直接清理，不重复翻正 */
            p->in_doc = 0;
            return;
        }
    }
    uint64_t slot = p->ring_count % DG_RING_CAP;
    size_t idlen = strlen(p->d_id);
    if (idlen > DG_ID_CAP - 1) idlen = DG_ID_CAP - 1;
    memcpy(p->ring[slot].id, p->d_id, idlen);
    p->ring[slot].id[idlen] = 0;
    p->ring[slot].digest = p->digest;
    p->ring[slot].used = 1;
    p->ring_count++;

    if (p->spool) spool_cleanup(p, 1);

    dg_commit_t c;
    memset(&c, 0, sizeof(c));
    snprintf(c.id, sizeof(c.id), "%s", p->d_id);
    snprintf(c.berth, sizeof(c.berth), "%s", p->d_berth);
    snprintf(c.yard, sizeof(c.yard), "%s", p->d_yard);
    c.n_items = p->n_items;
    c.gross_milli = p->sum_gross;
    c.net_milli = p->sum_net;
    c.max_class = p->max_class;
    c.digest = p->digest;
    c.items = p->spool ? NULL : p->stage;
    if (p->spool) snprintf(c.spool_final, sizeof(c.spool_final), "%s", p->spool_fin);
    p->st.commits++;
    if (p->on_commit) p->on_commit(p->ud, &c);
    p->in_doc = 0;
}

static void close_leaf(dg_parser* p, int id) {
    switch (id) {
    case TAG_NAME:
        if ((size_t)p->tx_n + 1 > sizeof(p->cur.name)) { abort_doc(p, DG_ERR_OVERFLOW); return; }
        memcpy(p->cur.name, p->text, (size_t)p->tx_n);
        p->cur.name[p->tx_n] = 0;
        break;
    case TAG_CLASS: {
        if (p->tx_n != 1 || p->text[0] < '1' || p->text[0] > '9') {
            abort_doc(p, DG_ERR_BAD_NUM); return;
        }
        p->cur.klass = (uint8_t)(p->text[0] - '0');
        break;
    }
    case TAG_NET:
        if (dg_parse_milli((const char*)p->text, (size_t)p->tx_n, &p->cur.net_milli)) {
            abort_doc(p, DG_ERR_BAD_NUM); return;
        }
        break;
    case TAG_GROSS:
        if (dg_parse_milli((const char*)p->text, (size_t)p->tx_n, &p->cur.gross_milli)) {
            abort_doc(p, DG_ERR_BAD_NUM); return;
        }
        break;
    default:
        break;
    }
    p->tx_n = 0;
}

static void close_item(dg_parser* p) {
    if (!p->have_item) { abort_doc(p, DG_ERR_MISMATCH); return; }
    p->cur.seq = p->n_items + 1;
    p->n_items++;
    p->sum_net += p->cur.net_milli;
    p->sum_gross += p->cur.gross_milli;
    if (p->cur.klass > p->max_class) p->max_class = p->cur.klass;
    p->digest = dg_canon_item(p->digest, &p->cur);

    if (p->spool) {
        if (!p->spool_fp) {
            snprintf(p->spool_tmp, sizeof(p->spool_tmp),
                     "%s/.dgspool.%s.tmp", p->spool_dir, p->d_id);
            snprintf(p->spool_fin, sizeof(p->spool_fin),
                     "%s/.dgspool.%s.final", p->spool_dir, p->d_id);
            p->spool_fp = fopen(p->spool_tmp, "wb");
            if (!p->spool_fp) { abort_doc(p, DG_ERR_OVERFLOW); return; }
        }
        char line[DG_NAME_CAP + 160];
        int n = snprintf(line, sizeof(line),
                         "%u|%s|%s|%u|%llu|%llu\n",
                         p->cur.seq, p->cur.code, p->cur.name,
                         (unsigned)p->cur.klass,
                         (unsigned long long)p->cur.net_milli,
                         (unsigned long long)p->cur.gross_milli);
        if (n < 0 || fwrite(line, 1, (size_t)n, p->spool_fp) != (size_t)n) {
            abort_doc(p, DG_ERR_OVERFLOW); return;
        }
    } else {
        if (p->n_items > DG_STAGE_CAP) { abort_doc(p, DG_ERR_STAGE_CAP); return; }
        p->stage[p->n_items - 1] = p->cur;
        if (p->n_items > p->st.stage_peak) p->st.stage_peak = p->n_items;
    }
    memset(&p->cur, 0, sizeof(p->cur));
    p->have_item = 0;
}

/* 尾签属性落快照 */
static dg_status_t tail_attr(tail_snap* t, const char* k,
                             const char* v, size_t vn) {
    if (!strcmp(k, "count")) {
        uint64_t x = 0;
        for (size_t i = 0; i < vn; i++) {
            if (v[i] < '0' || v[i] > '9') return DG_ERR_BAD_NUM;
            x = x * 10 + (uint64_t)(v[i] - '0');
        }
        t->count = (uint32_t)x; t->have_count = 1;
    } else if (!strcmp(k, "gross")) {
        if (dg_parse_milli(v, vn, &t->gross)) return DG_ERR_BAD_NUM;
        t->have_gross = 1;
    } else if (!strcmp(k, "digest")) {
        if (dg_parse_hex64(v, vn, &t->digest)) return DG_ERR_BAD_NUM;
        t->have_digest = 1;
    }
    return DG_OK;
}

static void start_tag(dg_parser* p, int id) {
    /* 根级守卫：decl 只允许在标签栈空时开启。若在残单内部（depth>0）
     * 遇到新的 <decl，说明前一单据已断且无闭合标签，立即整单作废，
     * 再以这份新单据为起点重新入栈（残单重同步的核心）。 */
    if (id == TAG_DECL && p->depth > 0) {
        abort_doc(p, DG_ERR_TRUNC);
        /* abort_doc 已把 depth 归零、state 置 GAP；下方正常入栈即重启 */
    }
    if (p->depth >= DG_STACK_CAP) { abort_doc(p, DG_ERR_STACK); return; }
    p->stack[p->depth++].id = (uint8_t)id;
    if ((uint32_t)p->depth > p->st.max_depth) p->st.max_depth = (uint32_t)p->depth;
    p->tx_n = 0;

    if (id == TAG_DECL) {
        /* 重入路径：abort 后 in_doc 已为 0，reset_doc 干净开新单 */
        reset_doc(p);
    } else if (id == TAG_ITEM) {
        if (!p->in_doc) { abort_doc(p, DG_ERR_MISMATCH); return; }
        memset(&p->cur, 0, sizeof(p->cur));
        p->have_item = 1;
    }
}

static void end_tag(dg_parser* p, int id) {
    if (p->depth == 0) { abort_doc(p, DG_ERR_MISMATCH); return; }
    int top = p->stack[p->depth - 1].id;
    if (top != id) { abort_doc(p, DG_ERR_MISMATCH); return; }
    p->depth--;

    switch (id) {
    case TAG_NAME: case TAG_CLASS: case TAG_NET: case TAG_GROSS:
        close_leaf(p, id);
        break;
    case TAG_ITEM:
        close_item(p);
        break;
    case TAG_TAIL:
        if (!p->tail.have_count || !p->tail.have_gross || !p->tail.have_digest
            || !audit_tail(p, p->tail.count, p->tail.gross, p->tail.digest)) {
            abort_doc(p, DG_ERR_TAIL); return;
        }
        p->tail_ok = 1;
        break;
    case TAG_CANCEL:
        abort_doc(p, DG_ERR_CANCELED);
        return;
    case TAG_DECL:
        if (!p->tail_ok) { abort_doc(p, DG_ERR_NO_TAIL); return; }
        commit_doc(p);
        break;
    default:
        break; /* items/unknown：结构已由栈匹配保证 */
    }
}

/* 把一个已解码 UTF-8 片段追加到当前文本/属性缓冲 */
static int emit_decoded(dg_parser* p, const uint8_t* b, int n, int target) {
    if (target == 0) {
        if (p->tx_n + n >= DG_TEXT_CAP) return -1;
        memcpy(p->text + p->tx_n, b, (size_t)n);
        p->tx_n += n;
    } else {
        if (p->av_n + n >= DG_ATTR_CAP) return -1;
        memcpy(p->attr_val + p->av_n, b, (size_t)n);
        p->av_n += n;
    }
    return 0;
}

static inline void step(dg_parser* p, uint8_t c) {
    switch (p->state) {
    case S_GAP:
        /* 残单重同步：严格逐字节匹配下一份单据起点 "<decl"（5 字节）。
         * 残尾里任何游离 '<'（如 "</item>"、"<gro"）都不得进入正常
         * 词法，以免污染对齐；完整匹配后标签名 "decl"（4 字节）就位，
         * 直接放行到起始标签名态等属性或 '>'。 */
        if (c == (uint8_t)"<decl"[p->resync_n]) {
            if (++p->resync_n == 5) {
                p->resync_n = 0;
                p->state = S_OPEN_NAME;
                p->tn_n = 4;
                memcpy(p->tagname, "decl", 4);
            }
        } else {
            p->resync_n = (c == '<') ? 1 : 0;
        }
        return;

    case S_LT:
        if (c == '!') { p->state = S_BANG; return; }
        if (c == '?') { p->state = S_PI; return; }
        if (c == '/') { p->state = S_CLOSE_NAME; p->tn_n = 0; p->tagname[0] = 0; return; }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            p->state = S_OPEN_NAME;
            p->tn_n = 0;
            p->tagname[p->tn_n++] = c;
            return;
        }
        abort_doc(p, DG_ERR_MISMATCH);
        return;

    case S_BANG:
        if (c == '-') { p->state = S_DASH1; return; }
        abort_doc(p, DG_ERR_MISMATCH);
        return;
    case S_DASH1:
        if (c == '-') { p->state = S_COMMENT; return; }
        abort_doc(p, DG_ERR_MISMATCH);
        return;
    case S_COMMENT:
        if (c == '-') p->state = S_COMMENT_D1;
        return;
    case S_COMMENT_D1:
        p->state = (c == '-') ? S_COMMENT_D2 : S_COMMENT;
        return;
    case S_COMMENT_D2:
        if (c == '>') { p->state = p->depth ? S_AFTER_TAG : S_GAP; return; }
        abort_doc(p, DG_ERR_MISMATCH);
        return;

    case S_PI:
        if (c == '?') p->state = S_PI_GT;
        return;
    case S_PI_GT:
        if (c == '>') { p->state = p->depth ? S_AFTER_TAG : S_GAP; return; }
        p->state = S_PI;
        return;

    case S_OPEN_NAME:
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            if (p->tn_n >= DG_TAGNAME_CAP) { abort_doc(p, DG_ERR_OVERFLOW); return; }
            p->tagname[p->tn_n++] = c;
            return;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            int id = tag_id_of(p->tagname, p->tn_n);
            start_tag(p, id);
            if (p->state == S_GAP && !p->in_doc) return; /* 词法硬错误 */
            p->state = S_AFTER_TAG;
            return;
        }
        if (c == '>') {
            int id = tag_id_of(p->tagname, p->tn_n);
            start_tag(p, id);
            if (p->state == S_GAP && !p->in_doc) return;
            p->state = is_leaf_id(id) ? S_LEAF_TEXT : S_AFTER_TAG;
            p->tx_n = 0;
            return;
        }
        if (c == '/') {
            int id = tag_id_of(p->tagname, p->tn_n);
            start_tag(p, id);
            if (p->state == S_GAP && !p->in_doc) return;
            p->sc = 1;
            p->state = S_AFTER_TAG;
            return;
        }
        abort_doc(p, DG_ERR_MISMATCH);
        return;

    case S_CLOSE_NAME:
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            if (p->tn_n >= DG_TAGNAME_CAP) { abort_doc(p, DG_ERR_OVERFLOW); return; }
            p->tagname[p->tn_n++] = c;
            return;
        }
        if (c == '>') {
            int id = tag_id_of(p->tagname, p->tn_n);
            end_tag(p, id);
            if (p->state == S_GAP) return;
            p->state = (p->depth == 0) ? S_GAP : S_AFTER_TAG;
            p->tn_n = 0;
            return;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return;
        abort_doc(p, DG_ERR_MISMATCH);
        return;

    case S_AFTER_TAG:
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return;
        if (c == '<') { p->state = S_LT; return; }
        if (c == '/') { p->sc = 1; return; }
        if (c == '>') {
            if (p->sc) {
                p->sc = 0;
                if (p->depth == 0) { abort_doc(p, DG_ERR_MISMATCH); return; }
                /* 自闭合标签与显式闭合同语义：尾签仍须三项核账，
                 * cancel 仍须整单作废 */
                int id = p->stack[p->depth - 1].id;
                end_tag(p, id);
                if (p->state == S_GAP) return;
                p->state = (p->depth == 0) ? S_GAP : S_AFTER_TAG;
                return;
            }
            int id = p->depth ? p->stack[p->depth - 1].id : TAG_UNK;
            p->state = is_leaf_id(id) ? S_LEAF_TEXT : S_AFTER_TAG;
            p->tx_n = 0;
            return;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            p->state = S_ATTR_NAME;
            p->ak_n = 0;
            p->attr_key[p->ak_n++] = c;
            p->av_n = 0;
            return;
        }
        /* 容器标签内部只允许空白与子标签；游离文本按错配整单作废 */
        abort_doc(p, DG_ERR_MISMATCH);
        return;

    case S_ATTR_NAME:
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            if (p->ak_n >= DG_TAGNAME_CAP) { abort_doc(p, DG_ERR_OVERFLOW); return; }
            p->attr_key[p->ak_n++] = c;
            return;
        }
        if (c == '=') { p->state = S_ATTR_EQ; return; }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            p->state = S_ATTR_AFTER_NAME; return;
        }
        abort_doc(p, DG_ERR_MISMATCH);
        return;
    case S_ATTR_AFTER_NAME:
        if (c == '=') { p->state = S_ATTR_EQ; return; }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return;
        abort_doc(p, DG_ERR_MISMATCH);
        return;
    case S_ATTR_EQ:
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return;
        if (c == '"')  { p->state = S_ATTR_Q1; p->av_n = 0; p->ent_quote = '"'; return; }
        if (c == '\'') { p->state = S_ATTR_Q2; p->av_n = 0; p->ent_quote = '\''; return; }
        abort_doc(p, DG_ERR_MISMATCH);
        return;
    case S_ATTR_Q1:
    case S_ATTR_Q2: {
        uint8_t q = (p->state == S_ATTR_Q1) ? '"' : '\'';
        if (c == '&') { p->ent_target = 1; p->ent_n = 0; p->state = S_ENT_ATTR; return; }
        if (c == q) {
            p->attr_key[p->ak_n] = 0;
            p->attr_val[p->av_n] = 0;
            int top = p->depth ? p->stack[p->depth - 1].id : TAG_UNK;
            if (top == TAG_TAIL) {
                dg_status_t e = tail_attr(&p->tail, (const char*)p->attr_key,
                                          (const char*)p->attr_val, (size_t)p->av_n);
                if (e) { abort_doc(p, e); return; }
            } else {
                attr_capture(p);
            }
            p->state = S_AFTER_TAG;
            return;
        }
        if (p->av_n + 1 >= DG_ATTR_CAP) { abort_doc(p, DG_ERR_OVERFLOW); return; }
        p->attr_val[p->av_n++] = c;
        return;
    }

    case S_LEAF_TEXT:
        if (c == '<') { p->state = S_LT; return; }
        if (c == '&') { p->ent_target = 0; p->ent_n = 0; p->state = S_ENT_TEXT; return; }
        if (p->tx_n + 1 >= DG_TEXT_CAP) { abort_doc(p, DG_ERR_OVERFLOW); return; }
        p->text[p->tx_n++] = c;
        return;

    case S_ENT_TEXT:
    case S_ENT_ATTR: {
        int is_text = (p->state == S_ENT_TEXT);
        /* 实体未闭合就遇到新标签 '<'：当前单据必已在实体中间被截断。
         * 整单作废，并把这个 '<' 作为重同步的首字节保留，使下一份
         * 单据（若以 <decl 起始）能被无损救回，不连带吞单。 */
        if (c == '<') {
            abort_doc(p, DG_ERR_TRUNC);
            p->resync_n = 1; /* 本字节即 '<'，GAP 从匹配第 2 字节继续 */
            return;
        }
        if (c == ';') {
            uint8_t out[16];
            int on;
            if (dg_entity_decode(p->ent, p->ent_n, out, sizeof(out), &on)) {
                abort_doc(p, DG_ERR_ENTITY); return;
            }
            if (emit_decoded(p, out, on, is_text ? 0 : 1)) {
                abort_doc(p, DG_ERR_OVERFLOW); return;
            }
            p->ent_n = 0;
            p->state = is_text ? S_LEAF_TEXT
                       : (p->ent_quote == '"' ? S_ATTR_Q1 : S_ATTR_Q2);
            return;
        }
        if (p->ent_n + 1 >= DG_ENT_CAP) { abort_doc(p, DG_ERR_ENTITY); return; }
        p->ent[p->ent_n++] = c;
        return;
    }
    }
}

void dg_parser_feed(dg_parser* p, const uint8_t* buf, size_t n) {
    uint64_t t0 = now_ns();
    p->st.bytes += n;
    for (size_t i = 0; i < n; i++) step(p, buf[i]);
    p->st.total_ns += now_ns() - t0;
}

void dg_parser_finish(dg_parser* p) {
    if (p->in_doc || p->depth > 0) abort_doc(p, DG_ERR_TRUNC);
}

void dg_parser_free(dg_parser* p) {
    if (!p) return;
    if (p->in_doc) spool_cleanup(p, 0);
    free(p);
}

const dg_stats* dg_parser_stats(const dg_parser* p) { return &p->st; }

void dg_parser_debug(const dg_parser* p, dg_debug_view* v) {
    memset(v, 0, sizeof(*v));
    v->n_items = p->n_items;
    v->sum_gross = p->sum_gross;
    v->sum_net = p->sum_net;
    v->digest = p->digest;
    v->max_class = p->max_class;
    snprintf(v->cur_name, sizeof(v->cur_name), "%s", p->cur.name);
}

const dg_item_t* dg_parser_debug_items(const dg_parser* p, uint32_t* n) {
    if (n) *n = p->n_items;
    return p->stage;
}
