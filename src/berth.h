/*
 * berth.h — 危化泊位放行台
 *
 * 输入只取上游已过尾签闭环核账的整单摘要；本侧叠加两类单调管制：
 *   1) 泊位雷暴禁靠：一旦开启不可撤销（单调）；
 *   2) 危化专用堆场隔离箱位：余量只减不增（单调）。
 * 靠泊证一经签发永久留痕，证号可追溯出证当时的尾签摘要与裁定，
 * 后续更正单不得改动旧证，只能产生新裁定。
 */
#ifndef BERTH_H
#define BERTH_H

#include "dg.h"

#define DG_BERTHS 8
#define DG_YARDS  6
#define DG_PERMIT_CAP 8192

typedef enum {
    RUL_APPROVE = 0,  /* 准予靠泊，已扣隔离箱位并出证 */
    RUL_DETAIN,       /* 扣留审查：上游货类升格为受限高危一类品 */
    RUL_STOPPED,      /* 拦停：本侧泊位雷暴禁靠 */
    RUL_DELAYED       /* 顺延：隔离箱位余量耗尽 */
} dg_ruling_t;

typedef struct {
    char     permit_no[24];
    char     decl_id[DG_ID_CAP];
    char     berth[16];
    char     yard[16];
    uint8_t  max_class;
    uint32_t n_items;
    uint64_t gross_milli;
    uint64_t digest;       /* 出证时的尾签摘要，终身留痕 */
    dg_ruling_t ruling;
    uint64_t seq;
} dg_permit_t;

typedef struct dg_berth_station dg_berth_station;

dg_berth_station* dg_berth_new(void);
void              dg_berth_free(dg_berth_station* s);

/* 单调管制接口：重复关闭/回补一律拒绝，保证只朝收紧方向移动 */
int  dg_berth_storm_on(dg_berth_station* s, const char* berth);
int  dg_berth_consume_slots(dg_berth_station* s, const char* yard, uint32_t n);

/* 对一份闭环摘要签发裁定；返回裁定号，出证记录可按证号回查 */
dg_ruling_t dg_berth_adjudicate(dg_berth_station* s, const dg_commit_t* c,
                                char permit_no_out[24]);

/* 老检查点回查：旧证终身不可改动，找不到返回 NULL */
const dg_permit_t* dg_berth_lookup(dg_berth_station* s, const char* permit_no);
uint32_t           dg_berth_permit_count(const dg_berth_station* s);
const dg_permit_t* dg_berth_at(const dg_berth_station* s, uint32_t idx);
const char*        dg_ruling_str(dg_ruling_t r);

#endif
