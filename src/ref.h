/*
 * ref.h — 整段通读参考解析器
 *
 * 三种模式：
 *   REF_SAFE   完整读完后一次解析，产出真值，用于和流式结果逐单对齐；
 *   REF_TREE   朴素整树解析：真的 malloc 出整棵节点树，遇残单直接崩溃退出，
 *              复现“整股塞进整树解析器、一碰残单全线崩溃”；
 *   REF_EAGER  边读边放：品项一离开词法即回调放行，尾签失配也拦不回，
 *              复现“篡改尾签报关单仍把前几箱漏进泊位计划”。
 */
#ifndef REF_H
#define REF_H

#include "dg.h"
#include "stream.h"

typedef enum { REF_SAFE = 0, REF_TREE = 1, REF_EAGER = 2 } dg_ref_mode;

typedef struct {
    uint64_t   commits;
    uint64_t   aborts;
    uint64_t   eager_leaks;   /* REF_EAGER：尾签失配前已提前放行的品项 */
    dg_commit_t* out;         /* 定容回调输出（由调用方给容量） */
    size_t     out_cap;
    size_t     out_n;
    dg_abort_fn on_abort;
    void*      ud;
} dg_ref_ctx;

/* 对一整段字节做解析；流模式要求每段恰为一份完整单据的缓冲 */
void dg_ref_parse(const uint8_t* buf, size_t n, dg_ref_mode mode, dg_ref_ctx* ctx);

#endif
