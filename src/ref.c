/*
 * ref.c — 整段通读参考实现与两类脆弱变体
 */
#include "ref.h"
#include <stdlib.h>
#include <string.h>

/* ---- 朴素整树节点：旧服务的内存形态，随单量线性膨胀 ---- */
typedef struct tnode {
    char* name;
    char* text;
    char** attr_k;
    char** attr_v;
    int    n_attr;
    struct tnode** kids;
    int    n_kids;
} tnode;

static tnode* tree_new(const char* name, int n) {
    tnode* t = (tnode*)calloc(1, sizeof(*t));
    t->name = (char*)malloc((size_t)n + 1);
    memcpy(t->name, name, (size_t)n);
    t->name[n] = 0;
    return t;
}
static void tree_free(tnode* t) {
    if (!t) return;
    free(t->name); free(t->text);
    for (int i = 0; i < t->n_attr; i++) { free(t->attr_k[i]); free(t->attr_v[i]); }
    free(t->attr_k); free(t->attr_v);
    for (int i = 0; i < t->n_kids; i++) tree_free(t->kids[i]);
    free(t->kids);
    free(t);
}
static void tree_attr(tnode* t, const char* k, int kn, const char* v, int vn) {
    t->attr_k = (char**)realloc(t->attr_k, sizeof(char*) * (size_t)(t->n_attr + 1));
    t->attr_v = (char**)realloc(t->attr_v, sizeof(char*) * (size_t)(t->n_attr + 1));
    t->attr_k[t->n_attr] = (char*)malloc((size_t)kn + 1);
    t->attr_v[t->n_attr] = (char*)malloc((size_t)vn + 1);
    memcpy(t->attr_k[t->n_attr], k, (size_t)kn); t->attr_k[t->n_attr][kn] = 0;
    memcpy(t->attr_v[t->n_attr], v, (size_t)vn); t->attr_v[t->n_attr][vn] = 0;
    t->n_attr++;
}
static void tree_add_kid(tnode* p, tnode* k) {
    p->kids = (tnode**)realloc(p->kids, sizeof(tnode*) * (size_t)(p->n_kids + 1));
    p->kids[p->n_kids++] = k;
}

/* 实体解码（整段版：无需跨块状态） */
static int decode_entities(const uint8_t* s, size_t n, dg_buf* out) {
    size_t i = 0;
    while (i < n) {
        if (s[i] == '&') {
            size_t j = i + 1;
            while (j < n && s[j] != ';') j++;
            if (j >= n) return -1;
            uint8_t tmp[16];
            int on;
            if (dg_entity_decode(s + i + 1, (int)(j - i - 1), tmp, 16, &on))
                return -1;
            dg_buf_put(out, tmp, (size_t)on);
            i = j + 1;
        } else {
            dg_buf_put(out, s + i, 1);
            i++;
        }
    }
    return 0;
}

typedef struct {
    const uint8_t* b;
    size_t n, i;
    int bad;
} sc;

static void skip_ws_sc(sc* z) {
    while (z->i < z->n) {
        uint8_t c = z->b[z->i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        z->i++;
    }
}

/* 标签 token：1=起始 2=闭合；NUL 分串的属性表、自闭合标志 */
static int next_tag(sc* z, dg_buf* name, dg_buf* keys, dg_buf* vals,
                    int* n_attr, int* self_close) {
    *n_attr = 0; *self_close = 0;
    name->n = keys->n = vals->n = 0;
    skip_ws_sc(z); /* PI/注释与标签之间允许空白 */
    if (z->i >= z->n) return 0; /* 干净 EOF：不是词法错误 */
    if (z->b[z->i] != '<') { z->bad = 1; return 0; }
    z->i++;
    if (z->i < z->n && z->b[z->i] == '?') {
        while (z->i < z->n && !(z->b[z->i] == '?' && z->i + 1 < z->n
                                && z->b[z->i + 1] == '>'))
            z->i++;
        z->i += 2;
        return next_tag(z, name, keys, vals, n_attr, self_close);
    }
    if (z->i < z->n && z->b[z->i] == '!') {
        if (z->i + 3 < z->n && z->b[z->i + 1] == '-' && z->b[z->i + 2] == '-') {
            z->i += 3;
            while (z->i + 2 < z->n &&
                   !(z->b[z->i] == '-' && z->b[z->i + 1] == '-'
                     && z->b[z->i + 2] == '>'))
                z->i++;
            z->i += 3;
            return next_tag(z, name, keys, vals, n_attr, self_close);
        }
        z->bad = 1; return 0;
    }
    int closing = 0;
    if (z->i < z->n && z->b[z->i] == '/') { closing = 1; z->i++; }
    while (z->i < z->n) {
        uint8_t c = z->b[z->i];
        if (c == '>' || c == ' ' || c == '\t' || c == '\n' || c == '\r'
            || c == '/') break;
        dg_buf_put(name, &c, 1);
        z->i++;
    }
    if (name->n == 0) { z->bad = 1; return 0; }
    dg_buf_put(name, "", 1); /* NUL 终止，供 strcmp/strlen 安全使用 */
    if (closing) {
        skip_ws_sc(z);
        if (z->i >= z->n || z->b[z->i] != '>') { z->bad = 1; return 0; }
        z->i++;
        return 2;
    }
    for (;;) {
        skip_ws_sc(z);
        if (z->i >= z->n) { z->bad = 1; return 0; }
        uint8_t c = z->b[z->i];
        if (c == '>') { z->i++; return 1; }
        if (c == '/') { *self_close = 1; z->i++; continue; }
        dg_buf ak = {0}, av = {0};
        while (z->i < z->n) {
            uint8_t d = z->b[z->i];
            if (d == '=' || d == ' ' || d == '\t' || d == '\n' || d == '\r') break;
            dg_buf_put(&ak, &d, 1);
            z->i++;
        }
        skip_ws_sc(z);
        if (z->i >= z->n || z->b[z->i] != '=') { dg_buf_free(&ak); z->bad = 1; return 0; }
        z->i++;
        skip_ws_sc(z);
        if (z->i >= z->n) { dg_buf_free(&ak); z->bad = 1; return 0; }
        uint8_t q = z->b[z->i];
        if (q != '"' && q != '\'') { dg_buf_free(&ak); z->bad = 1; return 0; }
        z->i++;
        while (z->i < z->n && z->b[z->i] != q) {
            dg_buf_put(&av, &z->b[z->i], 1);
            z->i++;
        }
        if (z->i >= z->n) { dg_buf_free(&ak); dg_buf_free(&av); z->bad = 1; return 0; }
        z->i++;
        dg_buf dec = {0};
        if (decode_entities(av.p, av.n, &dec)) {
            dg_buf_free(&ak); dg_buf_free(&av); dg_buf_free(&dec);
            z->bad = 1; return 0;
        }
        dg_buf_put(keys, ak.p, ak.n); dg_buf_put(keys, "", 1);
        dg_buf_put(vals, dec.p, dec.n); dg_buf_put(vals, "", 1);
        (*n_attr)++;
        dg_buf_free(&ak); dg_buf_free(&av); dg_buf_free(&dec);
    }
}

static const char* attr_get(dg_buf* keys, dg_buf* vals, int n_attr,
                            const char* key) {
    const char* kp = (const char*)keys->p;
    const char* vp = (const char*)vals->p;
    for (int a = 0; a < n_attr; a++) {
        size_t kl = strlen(kp), vl = strlen(vp);
        if (!strcmp(kp, key)) return vp;
        kp += kl + 1;
        vp += vl + 1;
    }
    return NULL;
}

/* 解析一份完整单据缓冲（起点为 '<'，到下一份起点之前的整段） */
static void parse_one(const uint8_t* buf, size_t n, dg_ref_mode mode,
                      dg_ref_ctx* ctx) {
    sc z = { buf, n, 0, 0 };
    dg_buf nm = {0}, keys = {0}, vals = {0}, raw = {0}, dec = {0};
    char tag_stack[DG_STACK_CAP][DG_TAGNAME_CAP];
    int depth = 0;
    int self_close, n_attr;

    dg_item_t cur; memset(&cur, 0, sizeof(cur));
    int have_item = 0, tail_ok = 0, canceled = 0;
    uint32_t n_items = 0; uint64_t sum_gross = 0, sum_net = 0;
    uint8_t max_class = 0; uint64_t digest = FNV1A_INIT;
    char did[DG_ID_CAP] = {0}, berth[16] = {0}, yard[16] = {0};
    tnode* tree_root = NULL;
    tnode* tree_sp[DG_STACK_CAP]; int tsp = 0;

    skip_ws_sc(&z);
    while (z.i < z.n && !z.bad) {
        /* 1) 起始/闭合标签 */
        size_t before = z.i;
        int kind = next_tag(&z, &nm, &keys, &vals, &n_attr, &self_close);
        if (!kind) break;
        const char* tname = (const char*)nm.p;

        if (mode == REF_TREE && kind == 1) {
            tnode* t = tree_new(tname, (int)nm.n);
            const char* kp = (const char*)keys.p;
            const char* vp = (const char*)vals.p;
            for (int a = 0; a < n_attr; a++) {
                tree_attr(t, kp, (int)strlen(kp), vp, (int)strlen(vp));
                kp += strlen(kp) + 1; vp += strlen(vp) + 1;
            }
            if (tsp > 0) tree_add_kid(tree_sp[tsp - 1], t);
            else tree_root = t;
            if (!self_close) tree_sp[tsp++] = t;
        }

        if (kind == 1) {
            if (!self_close) {
                if (depth >= DG_STACK_CAP) { z.bad = 1; break; }
                snprintf(tag_stack[depth], DG_TAGNAME_CAP, "%s", tname);
                depth++;
            }
            if (!strcmp(tname, "decl")) {
                const char* v = attr_get(&keys, &vals, n_attr, "id");
                if (v) snprintf(did, sizeof(did), "%s", v);
                v = attr_get(&keys, &vals, n_attr, "berth");
                if (v) snprintf(berth, sizeof(berth), "%s", v);
                v = attr_get(&keys, &vals, n_attr, "yard");
                if (v) snprintf(yard, sizeof(yard), "%s", v);
            } else if (!strcmp(tname, "item")) {
                memset(&cur, 0, sizeof(cur));
                have_item = 1;
                const char* v = attr_get(&keys, &vals, n_attr, "id");
                if (v) snprintf(cur.code, sizeof(cur.code), "%s", v);
            } else if (!strcmp(tname, "cancel")) {
                canceled = 1;
            } else if (!strcmp(tname, "tail")) {
                const char* c = attr_get(&keys, &vals, n_attr, "count");
                const char* g = attr_get(&keys, &vals, n_attr, "gross");
                const char* d = attr_get(&keys, &vals, n_attr, "digest");
                uint32_t tc = 0; uint64_t tg = 0, td = 0;
                if (!c || !g || !d) { z.bad = 1; break; }
                for (const char* q = c; *q; q++) {
                    if (*q < '0' || *q > '9') { z.bad = 1; break; }
                    tc = tc * 10 + (uint32_t)(*q - '0');
                }
                if (z.bad) break;
                if (dg_parse_milli(g, strlen(g), &tg)
                    || dg_parse_hex64(d, strlen(d), &td)) { z.bad = 1; break; }
                tail_ok = (tc == n_items && tg == sum_gross && td == digest);
                if (!tail_ok) z.bad = 1; /* 尾签失配：整单判废 */
            }

            /* 2) 叶标签起始则取文本，再期望闭合标签。
             * 注意 tname 指向 nm 缓冲，而读闭合标签的 next_tag 会复用
             * 同一缓冲，故先把开启标签名快照到独立数组。 */
            char leaf_name[DG_TAGNAME_CAP];
            snprintf(leaf_name, sizeof(leaf_name), "%s", tname);
            int is_leaf = !strcmp(leaf_name, "name") || !strcmp(leaf_name, "class")
                       || !strcmp(leaf_name, "net") || !strcmp(leaf_name, "gross");
            if (is_leaf && !self_close) {
                raw.n = 0;
                while (z.i < z.n && z.b[z.i] != '<')
                    dg_buf_put(&raw, &z.b[z.i++], 1);
                dec.n = 0;
                if (decode_entities(raw.p, raw.n, &dec)) { z.bad = 1; break; }
                if (!strcmp(leaf_name, "name")) {
                    snprintf(cur.name, sizeof(cur.name), "%.*s",
                             (int)(dec.n > DG_NAME_CAP - 1 ? DG_NAME_CAP - 1 : dec.n),
                             dec.p);
                } else if (!strcmp(leaf_name, "class")) {
                    if (dec.n != 1 || dec.p[0] < '1' || dec.p[0] > '9') { z.bad = 1; break; }
                    cur.klass = (uint8_t)(dec.p[0] - '0');
                } else {
                    uint64_t mv;
                    if (dg_parse_milli((const char*)dec.p, dec.n, &mv)) { z.bad = 1; break; }
                    if (!strcmp(leaf_name, "net")) cur.net_milli = mv;
                    else cur.gross_milli = mv;
                }
                int k2 = next_tag(&z, &nm, &keys, &vals, &n_attr, &self_close);
                if (k2 != 2 || strcmp((const char*)nm.p, leaf_name)) { z.bad = 1; break; }
                depth--;
                if (mode == REF_TREE) {
                    if (tsp == 0 || strcmp(tree_sp[tsp - 1]->name, leaf_name)) { z.bad = 1; break; }
                    tree_sp[tsp - 1]->text = strndup((const char*)dec.p, dec.n);
                    tsp--;
                }
            }
        } else {
            /* 闭合标签：栈匹配 */
            if (depth == 0 || strcmp(tag_stack[depth - 1], tname)) { z.bad = 1; break; }
            depth--;
            if (mode == REF_TREE) {
                if (tsp == 0 || strcmp(tree_sp[tsp - 1]->name, tname)) { z.bad = 1; break; }
                tsp--;
            }
            if (!strcmp(tname, "item")) {
                if (!have_item) { z.bad = 1; break; }
                cur.seq = n_items + 1;
                n_items++;
                sum_net += cur.net_milli;
                sum_gross += cur.gross_milli;
                if (cur.klass > max_class) max_class = cur.klass;
                digest = dg_canon_item(digest, &cur);
                if (mode == REF_EAGER) {
                    /* 脆弱变体：品项一出词法即放行，尾签尚未核账 */
                    ctx->eager_leaks++;
                }
                have_item = 0;
                memset(&cur, 0, sizeof(cur));
            } else if (!strcmp(tname, "decl")) {
                if (!tail_ok || canceled) z.bad = 1;
            }
        }
        (void)before;
    }

    int ok = !z.bad && depth == 0 && tail_ok && !canceled && tsp == 0;
    if (mode == REF_TREE && !ok) {
        /* 旧服务行为：整树解析器不设防，残单直接全线崩溃 */
        tree_free(tree_root);
        dg_buf_free(&nm); dg_buf_free(&keys); dg_buf_free(&vals);
        dg_buf_free(&raw); dg_buf_free(&dec);
        fprintf(stderr,
                "TREE-PARSER PANIC: malformed/truncated declaration '%.*s' "
                "left %d unclosed nodes, aborting whole pipeline\n",
                DG_ID_CAP, did, depth);
        fflush(stderr);
        abort();
    }
    if (mode == REF_TREE) tree_free(tree_root);
    if (!ok) {
        ctx->aborts++;
        if (ctx->on_abort) ctx->on_abort(ctx->ud, DG_ERR_TAIL);
    } else if (ctx->out_n < ctx->out_cap) {
        dg_commit_t* c = &ctx->out[ctx->out_n++];
        memset(c, 0, sizeof(*c));
        snprintf(c->id, sizeof(c->id), "%s", did);
        snprintf(c->berth, sizeof(c->berth), "%s", berth);
        snprintf(c->yard, sizeof(c->yard), "%s", yard);
        c->n_items = n_items;
        c->gross_milli = sum_gross;
        c->net_milli = sum_net;
        c->max_class = max_class;
        c->digest = digest;
        ctx->commits++;
    }

    dg_buf_free(&nm); dg_buf_free(&keys); dg_buf_free(&vals);
    dg_buf_free(&raw); dg_buf_free(&dec);
}

/* 以根级 "<decl" 为单据起点切分整段流，残单尾部自然落空并计入作废 */
void dg_ref_parse(const uint8_t* buf, size_t n, dg_ref_mode mode,
                  dg_ref_ctx* ctx) {
    size_t i = 0;
    while (i < n) {
        size_t start = n;
        for (size_t j = i; j + 5 <= n; j++) {
            if (buf[j] == '<' && !memcmp(buf + j, "<decl", 5)) { start = j; break; }
        }
        if (start == n) {
            if (i < n) ctx->aborts++; /* 末端残片 */
            break;
        }
        size_t end = n;
        for (size_t j = start + 5; j + 5 <= n; j++) {
            if (buf[j] == '<' && !memcmp(buf + j, "<decl", 5)) { end = j; break; }
        }
        parse_one(buf + start, end - start, mode, ctx);
        i = end;
    }
}
