/*
 * berth.c — 危化泊位放行台实现：管制单调、证书定容留痕
 */
#include "berth.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    char     name[16];
    int      storm;          /* 雷暴禁靠，置位后不可撤销 */
} berth_slot;

typedef struct {
    char     name[16];
    uint32_t slots;          /* 隔离箱位余量，单调下降 */
} yard_slot;

struct dg_berth_station {
    berth_slot berths[DG_BERTHS];
    yard_slot  yards[DG_YARDS];
    dg_permit_t permits[DG_PERMIT_CAP];
    uint32_t   n_permits;
    uint64_t   seq_gen;
};

const char* dg_ruling_str(dg_ruling_t r) {
    static const char* m[] = { "approve", "detain", "stopped", "delayed" };
    return m[(int)r];
}

dg_berth_station* dg_berth_new(void) {
    dg_berth_station* s = (dg_berth_station*)calloc(1, sizeof(*s));
    if (!s) return NULL;
    for (int i = 0; i < DG_BERTHS; i++)
        snprintf(s->berths[i].name, sizeof(s->berths[i].name), "B%d", i + 1);
    for (int i = 0; i < DG_YARDS; i++) {
        snprintf(s->yards[i].name, sizeof(s->yards[i].name), "Y%d", i + 1);
        s->yards[i].slots = 20000; /* 初始宽裕余量 */
    }
    return s;
}

void dg_berth_free(dg_berth_station* s) { free(s); }

static berth_slot* find_berth(dg_berth_station* s, const char* name) {
    for (int i = 0; i < DG_BERTHS; i++)
        if (!strcmp(s->berths[i].name, name)) return &s->berths[i];
    return NULL;
}
static yard_slot* find_yard(dg_berth_station* s, const char* name) {
    for (int i = 0; i < DG_YARDS; i++)
        if (!strcmp(s->yards[i].name, name)) return &s->yards[i];
    return NULL;
}

int dg_berth_storm_on(dg_berth_station* s, const char* berth) {
    berth_slot* b = find_berth(s, berth);
    if (!b) return -1;
    b->storm = 1; /* 只允许从关到开 */
    return 0;
}

int dg_berth_consume_slots(dg_berth_station* s, const char* yard, uint32_t n) {
    yard_slot* y = find_yard(s, yard);
    if (!y) return -1;
    if (n > y->slots) return -1; /* 不允许透支 */
    y->slots -= n;
    return 0;
}

dg_ruling_t dg_berth_adjudicate(dg_berth_station* s, const dg_commit_t* c,
                                char permit_no_out[24]) {
    if (s->n_permits >= DG_PERMIT_CAP) return RUL_DETAIN;

    dg_permit_t* p = &s->permits[s->n_permits];
    memset(p, 0, sizeof(*p));
    p->seq = ++s->seq_gen;
    snprintf(p->permit_no, sizeof(p->permit_no), "PB-%08llu",
             (unsigned long long)p->seq);
    snprintf(p->decl_id, sizeof(p->decl_id), "%s", c->id);
    snprintf(p->berth, sizeof(p->berth), "%s", c->berth);
    snprintf(p->yard, sizeof(p->yard), "%s", c->yard);
    p->max_class = c->max_class;
    p->n_items = c->n_items;
    p->gross_milli = c->gross_milli;
    p->digest = c->digest; /* 出证瞬间的尾签摘要固化 */

    /* 裁定优先级：上游货类翻盘 > 本侧气象管制 > 堆场箱位 */
    berth_slot* b = find_berth(s, c->berth);
    yard_slot*  y = find_yard(s, c->yard);
    if (c->max_class >= 9) {
        p->ruling = RUL_DETAIN;
    } else if (b && b->storm) {
        p->ruling = RUL_STOPPED;
    } else if (!y || y->slots == 0) {
        p->ruling = RUL_DELAYED;
    } else {
        p->ruling = RUL_APPROVE;
        y->slots--; /* 仅在准靠时实际占用一只隔离箱位 */
    }
    s->n_permits++;
    if (permit_no_out)
        snprintf(permit_no_out, 24, "%s", p->permit_no);
    return p->ruling;
}

const dg_permit_t* dg_berth_lookup(dg_berth_station* s, const char* permit_no) {
    for (uint32_t i = 0; i < s->n_permits; i++)
        if (!strcmp(s->permits[i].permit_no, permit_no)) return &s->permits[i];
    return NULL;
}

uint32_t dg_berth_permit_count(const dg_berth_station* s) {
    return s->n_permits;
}

const dg_permit_t* dg_berth_at(const dg_berth_station* s, uint32_t idx) {
    return idx < s->n_permits ? &s->permits[idx] : NULL;
}
