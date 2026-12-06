/**
 * @file    accept_queue.h
 * @brief   HBOS 自研网络接受队列原语
 *
 * @layer   net
 * @owner   src/net/
 * @stable  internal
 *
 * 索引头文件
 *   类型  hbos_accept_queue_t             接受队列结构
 *   宏    HBOS_ACCEPT_QUEUE_CAPACITY      队列容量上限
 *   函数  hbos_accept_queue_init           初始化队列
 *         hbos_accept_queue_set_limit        设置排队上限
 *         hbos_accept_queue_count            查询当前排队数
 *         hbos_accept_queue_push             入队连接槽位
 *         hbos_accept_queue_pop              出队连接槽位
 */
#ifndef HBOS_ACCEPT_QUEUE_H
#define HBOS_ACCEPT_QUEUE_H

#include <stdint.h>
#include "smp.h"

/* HBOS 自研 accept 队列：把队列的所有权与内存序集中在一个模块里，
 * 供 socket / epoll 适配层共用。不依赖任何外部内核 ABI。 */
#define HBOS_ACCEPT_QUEUE_CAPACITY 128

typedef struct {
    spinlock_t lock;
    uint16_t entries[HBOS_ACCEPT_QUEUE_CAPACITY];
    uint16_t read;
    uint16_t write;
    uint16_t count;
    uint16_t limit;
} hbos_accept_queue_t;

void hbos_accept_queue_init(hbos_accept_queue_t *queue);
void hbos_accept_queue_set_limit(hbos_accept_queue_t *queue,
                                      uint16_t limit);
uint16_t hbos_accept_queue_count(hbos_accept_queue_t *queue);
int hbos_accept_queue_push(hbos_accept_queue_t *queue,
                                uint16_t slot);
int hbos_accept_queue_pop(hbos_accept_queue_t *queue,
                               uint16_t *slot);

#endif
