/* kernel/drivers/virtio/virtio.c — virtqueue management. */
#include "san.h"
#include "virtio.h"
#include "pmm.h"
#include "string.h"

/* Rings are allocated as whole PMM pages (page-aligned, identity-mapped, so the
 * physical address equals the pointer). One page each is enough for queue sizes
 * up to 256 (desc 4 KiB, avail/used < 4 KiB). */
int virtq_alloc(struct virtq *vq, uint16_t size) {
    uint64_t d = pmm_alloc_page();
    uint64_t a = pmm_alloc_page();
    uint64_t u = pmm_alloc_page();
    if (!d || !a || !u)
        return -1;
    vq->desc  = (struct virtq_desc *)(uintptr_t)d;
    vq->avail = (struct virtq_avail *)(uintptr_t)a;
    vq->used  = (struct virtq_used *)(uintptr_t)u;
    vq->size  = size;
    virtq_reset(vq);
    return 0;
}

void virtq_reset(struct virtq *vq) {
    memset(vq->desc, 0, PAGE_SIZE);
    memset(vq->avail, 0, PAGE_SIZE);
    memset(vq->used, 0, PAGE_SIZE);
    vq->last_used = 0;
    vq->notify_off = 0;

    for (uint16_t i = 0; i < vq->size; i++)
        vq->desc[i].next = i + 1;
    vq->free_head = 0;
    vq->num_free = vq->size;
}

int virtq_idle(const struct virtq *vq) {
    virtio_mb();                          /* look at memory again, not at an old copy */
    uint16_t want = vq->avail->idx;
    return __atomic_load_n(&vq->used->idx, __ATOMIC_ACQUIRE) == want && vq->last_used == want;
}

int virtq_add(struct virtq *vq, const struct virtq_buf *bufs, int n) {
    if (n <= 0 || vq->num_free < n)
        return -1;
    uint16_t head = vq->free_head;
    uint16_t cur = head;
    for (int i = 0; i < n; i++) {
        uint16_t nxt = vq->desc[cur].next;
#if SAN_ADDR
        if (!bufs[i].write)
            san_read_out((const void *)(uintptr_t)bufs[i].phys, bufs[i].len);
#endif
        vq->desc[cur].addr = bufs[i].phys;
        vq->desc[cur].len  = bufs[i].len;
        vq->desc[cur].flags = bufs[i].write ? VIRTQ_DESC_F_WRITE : 0;
        if (i < n - 1) {
            vq->desc[cur].flags |= VIRTQ_DESC_F_NEXT;
            vq->desc[cur].next = nxt;     /* link to the next chain element */
        }
        cur = nxt;
    }
    vq->free_head = cur;
    vq->num_free -= n;
    return head;
}

void virtq_publish(struct virtq *vq, int head) {
    uint16_t i = vq->avail->idx;
    vq->avail->ring[i % vq->size] = (uint16_t)head;
    /* DDR-1262: the device sees the chain and its slot before the index, on every processor. */
    __atomic_store_n(&vq->avail->idx, (uint16_t)(i + 1), __ATOMIC_RELEASE);
}

int virtq_pop_used(struct virtq *vq, uint32_t *len_out) {
    /* DDR-1262: the device writes the index last; acquire, so that the entry is not read before it. */
    if (vq->last_used == __atomic_load_n(&vq->used->idx, __ATOMIC_ACQUIRE))
        return -1;
    struct virtq_used_elem *e = &vq->used->ring[vq->last_used % vq->size];
    uint16_t head = (uint16_t)e->id;
    if (len_out)
        *len_out = e->len;
#if SAN_ADDR
    uint32_t left = e->len;               /* what the device wrote, over the chain's buffers in order */
    for (uint16_t d = head; d < vq->size && left; d = vq->desc[d].next) {
        if (vq->desc[d].flags & VIRTQ_DESC_F_WRITE) {
            uint32_t n = vq->desc[d].len < left ? vq->desc[d].len : left;
            san_written((void *)(uintptr_t)vq->desc[d].addr, n);
            left -= n;
        }
        if (!(vq->desc[d].flags & VIRTQ_DESC_F_NEXT))
            break;
    }
#endif
    vq->last_used++;
    return head;
}

void virtq_free_chain(struct virtq *vq, int head) {
    uint16_t cur = (uint16_t)head;
    for (;;) {
        int has_next = vq->desc[cur].flags & VIRTQ_DESC_F_NEXT;
        uint16_t nxt = vq->desc[cur].next;
        vq->desc[cur].next = vq->free_head;
        vq->free_head = cur;
        vq->num_free++;
        if (!has_next)
            break;
        cur = nxt;
    }
}
