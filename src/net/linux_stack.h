/**
 * @file    linux_stack.h
 * @brief   Linux 兼容网络接受队列原语
 *
 * @layer   net
 * @owner   src/net/
 * @stable  internal
 *
 * 索引头文件
 *   类型  linux_net_accept_queue_t        接受队列结构
 *   宏    LINUX_NET_ACCEPT_QUEUE_CAPACITY 队列容量上限
 *   函数  linux_net_accept_queue_init      初始化队列
 *         linux_net_accept_queue_set_limit 设置排队上限
 *         linux_net_accept_queue_count     查询当前排队数
 *         linux_net_accept_queue_push      入队连接槽位
 *         linux_net_accept_queue_pop       出队连接槽位
 */
#ifndef HBOS_LINUX_STACK_H
#define HBOS_LINUX_STACK_H

#include <stdint.h>
#include "smp.h"

/* Small kernel-side primitive shared by Linux socket and epoll adapters.
 * It keeps the accept queue's ownership and memory ordering in one module. */
#define LINUX_NET_ACCEPT_QUEUE_CAPACITY 128

typedef struct {
    spinlock_t lock;
    uint16_t entries[LINUX_NET_ACCEPT_QUEUE_CAPACITY];
    uint16_t read;
    uint16_t write;
    uint16_t count;
    uint16_t limit;
} linux_net_accept_queue_t;

void linux_net_accept_queue_init(linux_net_accept_queue_t *queue);
void linux_net_accept_queue_set_limit(linux_net_accept_queue_t *queue,
                                      uint16_t limit);
uint16_t linux_net_accept_queue_count(linux_net_accept_queue_t *queue);
int linux_net_accept_queue_push(linux_net_accept_queue_t *queue,
                                uint16_t slot);
int linux_net_accept_queue_pop(linux_net_accept_queue_t *queue,
                               uint16_t *slot);

#endif
