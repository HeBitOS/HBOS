#include "accept_queue.h"
#include "string.h"

void hbos_accept_queue_init(hbos_accept_queue_t *queue) {
    if (!queue) return;
    memset(queue, 0, sizeof(*queue));
    queue->limit = HBOS_ACCEPT_QUEUE_CAPACITY;
}

void hbos_accept_queue_set_limit(hbos_accept_queue_t *queue,
                                      uint16_t limit) {
    if (!queue) return;
    if (limit == 0) limit = 1;
    if (limit > HBOS_ACCEPT_QUEUE_CAPACITY)
        limit = HBOS_ACCEPT_QUEUE_CAPACITY;
    spinlock_acquire(&queue->lock);
    queue->limit = limit;
    spinlock_release(&queue->lock);
}

uint16_t hbos_accept_queue_count(hbos_accept_queue_t *queue) {
    if (!queue) return 0;
    spinlock_acquire(&queue->lock);
    uint16_t count = queue->count;
    spinlock_release(&queue->lock);
    return count;
}

int hbos_accept_queue_push(hbos_accept_queue_t *queue,
                                uint16_t slot) {
    if (!queue) return -1;
    spinlock_acquire(&queue->lock);
    if (queue->count >= queue->limit) {
        spinlock_release(&queue->lock);
        return -1;
    }
    queue->entries[queue->write] = slot;
    queue->write = (uint16_t)((queue->write + 1U) %
                               HBOS_ACCEPT_QUEUE_CAPACITY);
    queue->count++;
    spinlock_release(&queue->lock);
    return 0;
}

int hbos_accept_queue_pop(hbos_accept_queue_t *queue,
                               uint16_t *slot) {
    if (!queue || !slot) return -1;
    spinlock_acquire(&queue->lock);
    if (!queue->count) {
        spinlock_release(&queue->lock);
        return -1;
    }
    *slot = queue->entries[queue->read];
    queue->read = (uint16_t)((queue->read + 1U) %
                              HBOS_ACCEPT_QUEUE_CAPACITY);
    queue->count--;
    spinlock_release(&queue->lock);
    return 0;
}
