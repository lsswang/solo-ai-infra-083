/*
 * stream.h — 不建整树的流式危化报关单属性状态机
 *
 * 两条在途暂存路径：
 *   spool=0 路径A：当前单据紧凑品项留在解析器内定长缓冲，尾签过关一次性
 *                  提交，零草稿写盘；触 DG_STAGE_CAP 上限即整单作废。
 *   spool=1 路径B：在途品项逐条流式写入草稿区，核毕原子改名翻正，
 *                  作废即删，内存不随单据明细量变化。
 */
#ifndef STREAM_H
#define STREAM_H

#include "dg.h"

typedef struct dg_parser dg_parser;
typedef void (*dg_commit_fn)(void* ud, const dg_commit_t* c);
typedef void (*dg_abort_fn)(void* ud, dg_status_t reason);

dg_parser* dg_parser_new(int spool, const char* spool_dir,
                         dg_commit_fn on_commit, dg_abort_fn on_abort,
                         void* ud);
void       dg_parser_free(dg_parser* p);

/* 可按任意粒度慢喂：1 字节、空块、跨块引号/实体/UTF-8 均等价 */
void       dg_parser_feed(dg_parser* p, const uint8_t* buf, size_t n);
/* 断流 EOF：在途未闭合单据按半途截断整单作废 */
void       dg_parser_finish(dg_parser* p);

typedef struct {
    uint64_t commits;     /* 尾签三项齐合、整体吐出的单据数 */
    uint64_t dup_hits;    /* 断流重连补灌的重复旧单命中数 */
    uint64_t aborts;      /* 各类整单作废数 */
    uint64_t bytes;
    uint64_t total_ns;    /* feed 全程墙钟 */
    uint64_t audit_ns;    /* 尾签核账用时 */
    uint32_t max_depth;   /* 标签栈观测到的最大深度 */
    uint32_t stage_peak;  /* 路径A单单品项缓冲峰值 */
} dg_stats;

const dg_stats* dg_parser_stats(const dg_parser* p);
const char*     dg_strerror(dg_status_t s);

/* 测试钩子：读取在途累加器与已暂存品项（作废前后均可） */
typedef struct {
    uint32_t n_items;
    uint64_t sum_gross, sum_net, digest;
    uint8_t  max_class;
    char     cur_name[DG_NAME_CAP];
} dg_debug_view;
void dg_parser_debug(const dg_parser* p, dg_debug_view* v);
/* 测试钩子：返回在途暂存品项指针（路径A），最多 *n 条 */
const dg_item_t* dg_parser_debug_items(const dg_parser* p, uint32_t* n);

#endif
